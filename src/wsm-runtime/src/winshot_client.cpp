#include "wsm/winshot_client.hpp"
#include "wsm/winshot_protocol.hpp"
#include "wsm/text_input.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/devices/window/window_link.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace wsm::runtime {

namespace {

bool free_loopback_port(uint16_t& port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    int len = sizeof(a);
    bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
              getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0;
    if (ok) port = ntohs(a.sin_port);
    closesocket(s);
    return ok;
}

int64_t mono_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr uintptr_t kNoSocket = ~static_cast<uintptr_t>(0);

} // namespace

WinshotClient::WinshotClient(std::function<std::string(uint16_t)> ssh_tunnel_command, std::function<void()> on_activity,
                             std::function<void(const std::string&)> log)
    : tunnel_cmd_(std::move(ssh_tunnel_command)), on_activity_(std::move(on_activity)), log_(std::move(log)) {}

WinshotClient::~WinshotClient() { stop(); }

void WinshotClient::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread(&WinshotClient::run, this);
}

void WinshotClient::stop() {
    if (running_.exchange(false)) {
        { std::lock_guard<std::mutex> lk(stop_mu_); }
        stop_cv_.notify_all();
        { std::lock_guard<std::mutex> lk(mu_); }
        place_cv_.notify_all();
        const uintptr_t s = sock_.load();
        if (s != kNoSocket) shutdown(static_cast<SOCKET>(s), SD_BOTH);   // unblocks recv; run() closes it
        std::lock_guard<std::mutex> lk(tunnel_mu_);
        if (tunnel_proc_) TerminateProcess(static_cast<HANDLE>(tunnel_proc_), 0);
    }
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

bool WinshotClient::wait_ms(int ms) {
    std::unique_lock<std::mutex> lk(stop_mu_);
    stop_cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return !running_.load(); });
    return running_.load();
}

void WinshotClient::close_tunnel() {
    std::lock_guard<std::mutex> lk(tunnel_mu_);
    if (tunnel_proc_) {
        TerminateProcess(static_cast<HANDLE>(tunnel_proc_), 0);
        CloseHandle(static_cast<HANDLE>(tunnel_proc_));
        tunnel_proc_ = nullptr;
    }
}

bool WinshotClient::open_tunnel(uint16_t& port) {
    if (!free_loopback_port(port)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE nul_in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE nul_out = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul_in; si.hStdOutput = nul_out; si.hStdError = nul_out;
    PROCESS_INFORMATION pi{};
    std::string cl = tunnel_cmd_(port);
    BOOL ok = create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
    if (nul_out != INVALID_HANDLE_VALUE) CloseHandle(nul_out);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    std::lock_guard<std::mutex> lk(tunnel_mu_);
    tunnel_proc_ = pi.hProcess;
    if (!running_.load()) TerminateProcess(pi.hProcess, 0);   // stop() raced with the spawn
    return true;
}

void WinshotClient::set_windows(const std::vector<uint32_t>& wids_in) {
    std::vector<uint32_t> wids = wids_in;
    std::sort(wids.begin(), wids.end());
    wids.erase(std::unique(wids.begin(), wids.end()), wids.end());
    static const int interval = [] {
        char v[16]{};
        int ms = GetEnvironmentVariableA("WSM_WINSHOT_INTERVAL", v, sizeof(v)) > 0 ? std::atoi(v) : 33;
        return std::clamp(ms, 10, 2000);
    }();
    std::string line;
    if (wids.empty()) line = "UNSUB\n";
    else {
        line = "SUB ";
        for (size_t i = 0; i < wids.size(); ++i) line += (i ? "," : "") + std::to_string(wids[i]);
        line += " " + std::to_string(interval) + "\n";
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (line == last_sub_) return;
        last_sub_ = line;
        wanted_ = wids;
        for (auto it = slots_.begin(); it != slots_.end();)
            it = std::binary_search(wids.begin(), wids.end(), it->first) ? std::next(it) : slots_.erase(it);
        // A slot must exist before its first frame arrives: incoming frames for ids without a slot are
        // dropped as "not subscribed". (Slots were once only ever erased here, so nothing was served.)
        for (uint32_t w : wids) slots_.try_emplace(w);
    }
    if (usable_.load()) send_line(line);
}

bool WinshotClient::send_line(const std::string& line) {
    std::lock_guard<std::mutex> lk(send_mu_);
    return out_ && out_(line.data(), line.size());   // the socket, or the bus session (docs/window-bus.md)
}

void WinshotClient::resend_subscription() {
    std::string line;
    { std::lock_guard<std::mutex> lk(mu_); line = last_sub_; }
    if (stats_.load()) send_line("STATS 1\n");
    send_line("FULL\n");
    if (!line.empty()) send_line(line);
}

void WinshotClient::set_stats(bool on) {
    if (stats_.exchange(on) == on) return;
    if (usable_.load()) send_line(on ? "STATS 1\n" : "STATS 0\n");   // an old helper answers ERR: harmless
}

bool WinshotClient::serving(uint32_t wid) const {
    if (!usable_.load()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(wid);
    return it != slots_.end() && it->second.ok;
}

bool WinshotClient::send_command(const std::string& line) {
    if (!usable_.load() || line.empty() || line.size() > 200) return false;
    for (unsigned char c : line)
        if (!(std::isalnum(c) || c == ' ' || c == '_' || c == '.' || c == '-')) return false;
    return send_line(line + "\n");
}

bool WinshotClient::send_text(const std::string& utf8) {
    if (!usable_.load() || utf8.empty() || utf8.size() > 4096) return false;
    return send_line("TYPE " + text::base64(utf8) + "\n");
}

bool WinshotClient::place(uint32_t wid, int x, int y, int w, int h, Placed& out, std::string* why, int timeout_ms) {
    auto fail = [&](const std::string& w_) { if (why) *why = w_; return false; };
    if (!usable_.load()) return fail("helper not connected");
    if (!ax_.load()) return fail("helper has no Accessibility permission");
    const std::string cmd = winshot::place_command(wid, x, y, w, h);
    if (cmd.empty()) return fail("frame out of range");
    std::lock_guard<std::mutex> one(place_mu_);
    {
        std::lock_guard<std::mutex> lk(mu_);
        place_wid_ = wid; place_kind_ = 0; place_why_.clear();
    }
    if (!send_line(cmd + "\n")) {
        std::lock_guard<std::mutex> lk(mu_);
        place_wid_ = 0;
        return fail("send failed");
    }
    std::unique_lock<std::mutex> lk(mu_);
    place_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                       [this] { return place_kind_ != 0 || !running_.load() || !usable_.load(); });
    const int kind = place_kind_;
    out = place_frame_;
    const std::string reason = place_why_;
    place_wid_ = 0; place_kind_ = 0;
    if (kind == 1) return true;
    return fail(kind == 2 ? reason : (usable_.load() && running_.load() ? "no answer in time" : "helper disconnected"));
}

bool WinshotClient::ask(int slot, const std::string& line, std::function<bool(const std::string&)> match, std::string& reply,
                        int timeout_ms) {
    if (!usable_.load() || line.empty()) return false;
    AskSlot& a = asks_[slot];
    std::lock_guard<std::mutex> one(a.one);
    {
        std::lock_guard<std::mutex> lk(mu_);
        a.match = std::move(match); a.done = false; a.reply.clear();
    }
    bool ok = send_line(line + "\n");
    std::unique_lock<std::mutex> lk(mu_);
    if (ok) place_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return a.done || !running_.load() || !usable_.load(); });
    ok = ok && a.done;
    reply = a.reply;
    a.match = nullptr; a.done = false;
    return ok;
}

bool WinshotClient::warp(int x, int y, int timeout_ms) {
    if (!canvas()) return false;
    std::string reply;
    if (!ask(1, winshot::warp_command(x, y), [](const std::string& t) { return winshot::parse_warp_reply(t).kind != winshot::WarpReply::None; },
             reply, timeout_ms))
        return false;
    return winshot::parse_warp_reply(reply).kind == winshot::WarpReply::Warped;
}

bool WinshotClient::arrange(const std::vector<winshot::ArrangeItem>& items, std::string* why, int timeout_ms) {
    if (!can_arrange()) { if (why) *why = "helper without ARRANGE (HELLO has no arrange=1)"; return false; }
    const std::string cmd = winshot::arrange_command(items);
    if (cmd.empty()) { if (why) *why = "bad arrangement"; return false; }
    std::string reply;
    if (!ask(0, cmd, [](const std::string& t) { return winshot::parse_arrange_reply(t).kind != winshot::ArrangeReply::None; }, reply, timeout_ms)) {
        if (why) *why = "no answer in time";
        return false;
    }
    const auto r = winshot::parse_arrange_reply(reply);
    if (r.kind != winshot::ArrangeReply::Arranged) { if (why) *why = r.why; return false; }
    return true;
}

bool WinshotClient::displays(std::vector<winshot::DisplayInfo>& out, int timeout_ms) {
    if (!canvas()) return false;
    std::string reply;
    auto is = [](const std::string& t) { return t.rfind("DISPLAYS ", 0) == 0 || t.rfind("ERR displays", 0) == 0 || winshot::unknown_command_reply(t, "DISPLAYS"); };
    if (!ask(0, "DISPLAYS", is, reply, timeout_ms)) return false;
    return winshot::parse_displays_reply(reply, out);
}

std::vector<winshot::DisplayInfo> WinshotClient::last_displays(uint64_t* gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (gen) *gen = displays_gen_;
    return displays_;
}

bool WinshotClient::winstate(uint32_t wid, winshot::WinStateReply& out, std::string* why, int timeout_ms) {
    if (!canvas()) { if (why) *why = "helper without canvas commands"; return false; }
    if (!ax_.load()) { if (why) *why = "helper has no Accessibility permission"; return false; }
    std::string reply;
    auto is = [wid](const std::string& t) {
        if (winshot::unknown_command_reply(t, "WINSTATE")) return true;
        const auto r = winshot::parse_winstate_reply(t);
        return r.kind != winshot::WinStateReply::None && r.wid == wid;
    };
    if (!ask(0, winshot::winstate_command(wid), is, reply, timeout_ms)) { if (why) *why = "no answer in time"; return false; }
    out = winshot::parse_winstate_reply(reply);
    if (out.kind != winshot::WinStateReply::State) { if (why) *why = out.why.empty() ? reply : out.why; return false; }
    return true;
}

bool WinshotClient::chrome(uint32_t wid, winshot::ChromeReply& out, std::string* why, int timeout_ms) {
    if (!winbtn()) { if (why) *why = "helper without traffic-light commands"; return false; }
    std::string reply;
    auto is = [wid](const std::string& t) {
        if (winshot::unknown_command_reply(t, "CHROME")) return true;
        const auto r = winshot::parse_chrome_reply(t);
        return r.kind != winshot::ChromeReply::None && r.wid == wid;
    };
    if (!ask(2, winshot::chrome_command(wid), is, reply, timeout_ms)) { if (why) *why = "no answer in time"; return false; }
    out = winshot::parse_chrome_reply(reply);
    if (out.kind != winshot::ChromeReply::State) { if (why) *why = out.why.empty() ? reply : out.why; return false; }
    return true;
}

bool WinshotClient::press(uint32_t wid, const std::string& what, std::string* why, int timeout_ms) {
    if (!winbtn()) { if (why) *why = "helper without traffic-light commands"; return false; }
    std::string reply;
    auto is = [wid, what](const std::string& t) {
        if (winshot::unknown_command_reply(t, "WINBTN")) return true;
        const auto r = winshot::parse_winbtn_reply(t);
        return r.kind != winshot::WinbtnReply::None && r.wid == wid && r.what == what;
    };
    if (!ask(2, winshot::winbtn_command(wid, what), is, reply, timeout_ms)) { if (why) *why = "no answer in time"; return false; }
    const auto r = winshot::parse_winbtn_reply(reply);
    if (r.kind != winshot::WinbtnReply::Done) { if (why) *why = r.why.empty() ? reply : r.why; return false; }
    return true;
}

bool WinshotClient::set_fullscreen(uint32_t wid, bool on, std::string* why, int timeout_ms) {
    if (!canvas() || !ax_.load()) { if (why) *why = "helper cannot (canvas commands or Accessibility missing)"; return false; }
    std::string reply;
    auto is = [wid](const std::string& t) {
        if (winshot::unknown_command_reply(t, "FULLSCREEN")) return true;
        const auto r = winshot::parse_fullscreen_reply(t);
        return r.kind != winshot::FullscreenReply::None && r.wid == wid;
    };
    if (!ask(0, winshot::fullscreen_command(wid, on), is, reply, timeout_ms)) { if (why) *why = "no answer in time"; return false; }
    const auto r = winshot::parse_fullscreen_reply(reply);
    if (r.kind != winshot::FullscreenReply::Done) { if (why) *why = r.why.empty() ? reply : r.why; return false; }
    return r.on == on;
}

std::string WinshotClient::why_not(uint32_t wid) const {
    if (!usable_.load()) return "not usable (tunnel/helper down or permission denied)";
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(wid);
    if (it == slots_.end()) return "no slot (window not subscribed yet)";
    if (!it->second.ok) return "slot not ok (no valid frame received yet)";
    return {};
}

bool WinshotClient::take(uint32_t wid, Frame& out) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(wid);
    if (it == slots_.end() || !it->second.ok || !it->second.fresh) return false;
    out.w = it->second.frame.w; out.h = it->second.frame.h; out.seq = it->second.frame.seq;
    out.bgra = it->second.frame.bgra;               // copy: the slot keeps its picture as the base for partial frames
    const Frame& f = it->second.frame;
    out.transfer_ms = f.transfer_ms; out.arrived_ms = f.arrived_ms; out.capture_ms = f.capture_ms; out.encode_ms = f.encode_ms;
    out.wire_bytes = f.wire_bytes; out.raw_bytes = f.raw_bytes; out.merged = f.merged;
    it->second.taken_seq = out.seq;
    it->second.fresh = false;
    taken_.fetch_add(1);
    return true;
}

std::string WinshotClient::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t ok = 0;
    for (auto& [w, s] : slots_) ok += s.ok ? 1 : 0;
    return std::string("usable=") + (usable_.load() ? "1" : "0") + " windows=" + std::to_string(slots_.size()) +
           " serving=" + std::to_string(ok) + " full=" + std::to_string(frames_full_.load()) +
           " partial=" + std::to_string(frames_partial_.load()) + " used=" + std::to_string(taken_.load()) +
           " MB=" + std::to_string(bytes_.load() >> 20) + " via=" + (via_bus_.load() ? "bus" : "ssh") + " hello=\"" + hello_ + "\"";
}

// One connection to the helper, over whatever carries it (`in` reads its bytes: >0, or <=0 when the connection is over;
// send_line writes through out_). Returns whether the helper said HELLO.
bool WinshotClient::session(const std::function<int(uint8_t*, size_t)>& in) {
    // PROTO 3: partial frames, LZ4-compressed when that is smaller (formats 3/4). A helper that only knows
    // PROTO 2 takes it as 2 (it clamps), so this works with old and new guests. Before SUB: TCP keeps the order.
    static const bool lz4_env_off = [] { char v[4]{}; return GetEnvironmentVariableA("WSM_WINSHOT_LZ4", v, sizeof(v)) > 0 && v[0] == '0'; }();
    send_line(no_lz4_.load() || lz4_env_off ? "PROTO 2\n" : "PROTO 3\n");

    winshot::FrameDecoder dec;
    bool got_hello = false;
    int64_t last_log = mono_ms();
    std::vector<uint8_t> chunk(256 * 1024);
    double frame_start = -1;                         // first byte of the frame being received (steady ms)
    auto ms_now = [] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    // DISPLAYS (asked, or a change the helper reports by itself) and the answers to the canvas commands (ask()).
    auto canvas_answer = [this](const std::string& text) {
        bool answered = false;
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<winshot::DisplayInfo> ds;
        if (winshot::parse_displays_reply(text, ds)) { displays_ = std::move(ds); ++displays_gen_; answered = true; }
        for (AskSlot& a : asks_)
            if (a.match && !a.done && a.match(text)) { a.reply = text; a.done = true; answered = true; break; }
        return answered;
    };
    auto sink = [&](const winshot::Event& e) {
        using K = winshot::Event;
        const double done = ms_now();
        const double transfer = frame_start >= 0 ? done - frame_start : 0;
        frame_start = -1;
        if (e.kind == K::Control && e.text.rfind("STAT ", 0) == 0) {
            // STAT <wid> <seq> <capture_us> <encode_us>: the helper's times for a frame it sent.
            unsigned wid = 0, seq = 0; long cap = -1, enc = -1;
            if (std::sscanf(e.text.c_str() + 5, "%u %u %ld %ld", &wid, &seq, &cap, &enc) >= 3) {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto it = slots_.find(wid); it != slots_.end()) {
                    it->second.frame.capture_ms = cap >= 0 ? cap / 1000.0 : -1;
                    it->second.frame.encode_ms = enc >= 0 ? enc / 1000.0 : -1;
                }
            }
            return;
        }
        if (e.kind == K::Control) {
            if (e.text.rfind("HELLO", 0) == 0) {
                const bool granted = e.text.find("perm=granted") != std::string::npos;
                const bool was_usable = usable_.load();
                { std::lock_guard<std::mutex> lk(mu_); hello_ = e.text; }
                if (!got_hello || granted != was_usable) log_("winshot: " + e.text);
                got_hello = true;
                backoff_ = 1000;
                usable_.store(granted);
                ax_.store(winshot::hello_ax(e.text));
                canvas_.store(winshot::hello_canvas(e.text));
                winbtn_.store(winshot::hello_winbtn(e.text));
                arrange_.store(winshot::hello_arrange(e.text));
                lz4_.store(e.text.find(" lz4") != std::string::npos);
                if (granted && !was_usable) resend_subscription();
                else if (!granted) { std::lock_guard<std::mutex> lk(mu_); for (auto& [w, sl] : slots_) { sl.ok = false; sl.fresh = false; } }
            } else if (const auto pr = winshot::parse_place_reply(e.text); pr.kind != winshot::PlaceReply::None) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (pr.wid == place_wid_ && place_kind_ == 0) {
                        place_kind_ = pr.kind == winshot::PlaceReply::Placed ? 1 : 2;
                        place_frame_ = {pr.x, pr.y, pr.w, pr.h};
                        place_why_ = pr.why;
                    }
                }
                place_cv_.notify_all();
            } else if (canvas_answer(e.text)) {
                place_cv_.notify_all();
            } else if (e.text.rfind("PONG", 0) != 0) {
                log_("winshot: helper says: " + e.text);          // e.g. "ERR accessibility" after TYPE
            }
            return;
        }
        bool need_full = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = slots_.find(e.wid);
            if (it == slots_.end()) return;          // not (or no longer) subscribed
            Slot& sl = it->second;
            Frame& fr = sl.frame;
            if (e.kind != K::Gone) {
                if (!sl.fresh) { fr.wire_bytes = fr.raw_bytes = 0; fr.merged = 0; }   // taken since: start counting again
                fr.transfer_ms = transfer; fr.arrived_ms = done;
                fr.wire_bytes += e.wire_len; fr.raw_bytes += e.px_len; ++fr.merged;
            }
            if (e.kind == K::Gone) { sl.ok = false; sl.fresh = false; }
            else if (e.kind == K::Full) {
                fr.w = static_cast<int>(e.width); fr.h = static_cast<int>(e.height); fr.seq = e.seq;
                fr.bgra.assign(e.px, e.px + e.px_len);   // reuses the slot's capacity
                sl.ok = true; sl.fresh = true;
                frames_full_.fetch_add(1);
            } else {                                 // Partial: needs the picture it applies to
                if (!sl.ok || fr.w != static_cast<int>(e.width) || fr.h != static_cast<int>(e.height) ||
                    fr.bgra.size() != static_cast<size_t>(e.width) * e.height * 4) {
                    sl.ok = false; sl.fresh = false; need_full = true;
                } else {
                    const size_t rb = static_cast<size_t>(e.w) * 4;
                    for (uint32_t r = 0; r < e.h; ++r)
                        std::memcpy(&fr.bgra[(static_cast<size_t>(e.y + r) * e.width + e.x) * 4], e.px + r * rb, rb);
                    fr.seq = e.seq; sl.fresh = true;
                    frames_partial_.fetch_add(1);
                }
            }
        }
        if (need_full) { send_line("FULL\n"); }      // lost the base: ask for whole frames again
    };
    for (;;) {
        const int r = in(chunk.data(), chunk.size());
        if (r <= 0) break;
        if (frame_start < 0) frame_start = ms_now();   // approximately the first byte of the next frame
        bytes_.fetch_add(static_cast<uint64_t>(r));
        if (!dec.feed(chunk.data(), static_cast<size_t>(r), sink)) {
            log_("winshot: protocol error: " + dec.error());
            // The helper's LZ4 does not decode here: uncompressed frames from the next connection on.
            if (dec.error().find("LZ4") != std::string::npos && !no_lz4_.exchange(true)) log_("winshot: LZ4 frames off (PROTO 2)");
            break;
        }
        if (on_activity_) on_activity_();
        if (mono_ms() - last_log > 10000) { last_log = mono_ms(); log_("winshot: " + status()); }
    }
    usable_.store(false);
    ax_.store(false);
    canvas_.store(false);
    winbtn_.store(false);
    arrange_.store(false);
    { std::lock_guard<std::mutex> lk(mu_); displays_.clear(); displays_gen_ = 0; }
    place_cv_.notify_all();                          // a PLACE waiting for its answer gives up now
    { std::lock_guard<std::mutex> lk(mu_); for (auto& [w, sl] : slots_) { sl.ok = false; sl.fresh = false; } }
    if (on_activity_) on_activity_();                // fall back to the crop path now
    return got_hello;
}

// Window pictures over the WSM bus (docs/window-bus.md): when the guest's wsm-winbus holds the window channel open,
// one session runs through shared memory, with no ssh process and no TCP on the host. Returns false when no session
// could start (channel not open), true after a session (whether or not it worked: bus_fails_ counts the bad ones).
bool WinshotClient::run_bus_session() {
    static const bool off = [] { char v[4]{}; return GetEnvironmentVariableA("WSM_WINSHOT_BUS", v, sizeof(v)) > 0 && v[0] == '0'; }();
    auto& link = devices::window::link();
    if (off || bus_fails_ >= 3 || !link.wait_attached(bus_tried_ ? 0 : 1500)) return false;
    bus_tried_ = true;
    const uint32_t sid = link.begin();
    if (!sid) return false;
    {
        std::lock_guard<std::mutex> lk(send_mu_);
        out_ = [&link, sid](const char* p, size_t n) { return link.write(sid, p, n); };
    }
    via_bus_.store(true);
    log_("winshot: connecting through the WSM bus (no ssh tunnel)");
    const bool hello = session([this, &link, sid](uint8_t* b, size_t cap) {
        for (;;) {                                   // short waits: stop() is seen within 200 ms
            const int r = link.read(sid, b, cap, 200);
            if (r != 0) return r;
            if (!running_.load()) return -1;
        }
    });
    {
        std::lock_guard<std::mutex> lk(send_mu_);
        out_ = nullptr;
    }
    via_bus_.store(false);
    bus_fails_ = hello ? 0 : bus_fails_ + 1;
    if (!hello) log_("winshot: bus session ended without HELLO (is wsm_winshot running, and can wsm-winbus reach it?)");
    return true;
}

void WinshotClient::run() {
    backoff_ = 1000;
    while (running_.load()) {
        if (run_bus_session()) {
            if (!running_.load()) break;
            if (bus_fails_ == 0) log_("winshot: bus session over, retrying");
            if (!wait_ms(bus_fails_ ? backoff_ : 250)) break;
            if (bus_fails_) backoff_ = std::min(backoff_ * 2, 15000);
            continue;
        }
        if (bus_fails_ >= 3) bus_fails_ = 0;         // the bus failed 3 times: one round over ssh, then the bus again
        int& backoff = backoff_;
        uint16_t port = 0;
        if (!open_tunnel(port)) {
            log_("winshot: cannot start ssh tunnel");
            if (!wait_ms(backoff)) break;
            backoff = std::min(backoff * 2, 15000);
            continue;
        }
        // The tunnel needs a moment (ssh handshake); retry the TCP connect while it lives. If its port
        // was taken meanwhile, ssh exits (ExitOnForwardFailure) and a fresh port is tried.
        SOCKET s = INVALID_SOCKET;
        for (int i = 0; i < 40 && running_.load(); ++i) {
            HANDLE proc;
            { std::lock_guard<std::mutex> lk(tunnel_mu_); proc = static_cast<HANDLE>(tunnel_proc_); }
            if (!proc || WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) break;
            s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(port);
            if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) break;
            closesocket(s); s = INVALID_SOCKET;
            if (!wait_ms(250)) break;
        }
        if (s == INVALID_SOCKET || !running_.load()) {
            if (s != INVALID_SOCKET) closesocket(s);
            close_tunnel();
            if (!running_.load() || !wait_ms(backoff)) break;
            backoff = std::min(backoff * 2, 15000);
            continue;
        }
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        sock_.store(static_cast<uintptr_t>(s));
        if (!running_.load()) { shutdown(s, SD_BOTH); }
        {
            std::lock_guard<std::mutex> lk(send_mu_);
            out_ = [s](const char* p, size_t n) {
                while (n) {
                    const int r = send(s, p, static_cast<int>(n), 0);
                    if (r <= 0) return false;
                    p += r; n -= static_cast<size_t>(r);
                }
                return true;
            };
        }
        session([s](uint8_t* b, size_t cap) { return recv(s, reinterpret_cast<char*>(b), static_cast<int>(cap), 0); });
        sock_.store(kNoSocket);
        { std::lock_guard<std::mutex> lk(send_mu_); out_ = nullptr; closesocket(s); }
        close_tunnel();
        if (running_.load()) {
            log_("winshot: connection lost, retrying");
            if (!wait_ms(backoff)) break;
            backoff = std::min(backoff * 2, 15000);
        }
    }
}

} // namespace wsm::runtime
