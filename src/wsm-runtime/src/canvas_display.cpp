// Step B canvas display: frame sources for one head and the controller that plugs display 1, arranges the streamed
// windows on it and puts them back. See canvas_display.hpp; decisions live in canvas_state.hpp / canvas_layout.hpp.
#include "wsm/canvas_display.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/winshot_client.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace wsm::runtime {

namespace {

using canvas::Rect;

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool rd(SOCKET s, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    while (len) {
        const int n = recv(s, p, static_cast<int>(len > (1u << 20) ? (1u << 20) : len), 0);
        if (n <= 0) return false;
        p += n; len -= static_cast<size_t>(n);
    }
    return true;
}
bool wr(SOCKET s, const void* buf, size_t len) {
    auto* p = static_cast<const char*>(buf);
    while (len) {
        const int n = send(s, p, static_cast<int>(len), 0);
        if (n <= 0) return false;
        p += n; len -= static_cast<size_t>(n);
    }
    return true;
}
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

Rect unite(const Rect& a, const Rect& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.right(), b.right()), y1 = std::max(a.bottom(), b.bottom());
    return {x0, y0, x1 - x0, y1 - y0};
}

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
        else o += c;
    }
    return o;
}

// ---------------------------------------------------------------- VNC head N

// The same RFB 3.8 raw reader as WindowStreamer::vnc_loop (head 0), for the server QEMU runs for another head.
class VncSource final : public CanvasFrameSource {
public:
    VncSource(int port, std::function<void()> on_frame) : port_(port), on_frame_(std::move(on_frame)) {}
    ~VncSource() override { stop(); }
    void start() override {
        if (running_.exchange(true)) return;
        thread_ = std::thread([this] { run(); });
    }
    void stop() override {
        if (!running_.exchange(false)) { if (thread_.joinable()) thread_.join(); return; }
        const uintptr_t s = sock_.exchange(static_cast<uintptr_t>(INVALID_SOCKET));
        if (s != static_cast<uintptr_t>(INVALID_SOCKET)) closesocket(static_cast<SOCKET>(s));   // ends a blocked recv
        if (thread_.joinable()) thread_.join();
    }
    const char* name() const override { return "vnc"; }
    int failures() const override { return failures_.load(); }
    uint64_t frames() const override { return frames_.load(); }
    bool frame_size(int& w, int& h) const override {
        std::lock_guard<std::mutex> lk(mu_);
        if (w_ <= 0 || h_ <= 0 || !have_) return false;
        w = w_; h = h_;
        return true;
    }
    bool read(const std::function<void(const View&)>& fn) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!have_ || w_ <= 0 || h_ <= 0) return false;
        View v;
        v.px = fb_.data(); v.w = w_; v.h = h_; v.bpp = 4; v.dirty = dirty_; v.seq = seq_;
        fn(v);
        dirty_ = {};
        return true;
    }

private:
    bool wait(int ms) {
        for (int i = 0; i < ms / 50 && running_.load(); ++i) Sleep(50);
        return running_.load();
    }
    void run() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        while (running_.load()) {
            SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(static_cast<u_short>(port_));
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
                if (s != INVALID_SOCKET) closesocket(s);
                ++failures_;
                if (!wait(1000)) break;
                continue;
            }
            sock_.store(static_cast<uintptr_t>(s));
            if (!running_.load()) {                       // stop() ran between the connect and the store
                if (sock_.exchange(static_cast<uintptr_t>(INVALID_SOCKET)) != static_cast<uintptr_t>(INVALID_SOCKET)) closesocket(s);
                break;
            }
            BOOL nd = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
            int rcv = 8 << 20;
            setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
            const bool good = session(s);
            if (!good) ++failures_;
            if (sock_.exchange(static_cast<uintptr_t>(INVALID_SOCKET)) != static_cast<uintptr_t>(INVALID_SOCKET)) closesocket(s);
            { std::lock_guard<std::mutex> lk(mu_); have_ = false; }
            if (!wait(500)) break;
        }
        WSACleanup();
    }
    // One connection. True when it delivered frames and ended without a protocol error (the server closed it).
    bool session(SOCKET s) {
        uint8_t b[64];
        bool ok = rd(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && wr(s, "RFB 003.008\n", 12);
        uint8_t ntypes = 0;
        ok = ok && rd(s, &ntypes, 1) && ntypes > 0 && rd(s, b, ntypes);
        uint8_t none = 1;
        ok = ok && wr(s, &none, 1) && rd(s, b, 4) && be32(b) == 0;
        uint8_t shared = 1;                               // other viewers of the same head may stay
        ok = ok && wr(s, &shared, 1) && rd(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        const uint32_t name_len = ok ? be32(b + 20) : 0;
        if (name_len > 4096) return false;
        std::vector<uint8_t> name(name_len);
        ok = ok && (name_len == 0 || rd(s, name.data(), name_len));
        const uint8_t setfmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};   // B,G,R,X
        ok = ok && wr(s, setfmt, sizeof(setfmt));
        const uint8_t setenc[12] = {2, 0, 0, 2, 0, 0, 0, 0 /*raw*/, 0xFF, 0xFF, 0xFF, 0x21 /*DesktopSize*/};
        ok = ok && wr(s, setenc, sizeof(setenc));
        if (!ok || w <= 0 || h <= 0) return false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            w_ = w; h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
            dirty_ = {};
            have_ = false;
        }
        auto request = [&](bool incremental) {
            const uint8_t r[10] = {3, static_cast<uint8_t>(incremental ? 1 : 0), 0, 0, 0, 0,
                                   static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
            return wr(s, r, sizeof(r));
        };
        if (!request(false)) return false;
        DWORD rto = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
        std::vector<uint8_t> row;
        bool delivered = false;
        while (running_.load()) {
            uint8_t type = 0;
            if (!rd(s, &type, 1)) {
                if (WSAGetLastError() == WSAETIMEDOUT && running_.load()) continue;   // nothing changed on that head
                return delivered;
            }
            if (type == 0) {                                      // FramebufferUpdate
                if (!rd(s, b, 3)) return delivered;
                const int n = be16(b + 1);
                Rect changed;
                for (int i = 0; i < n; ++i) {
                    if (!rd(s, b, 12)) return delivered;
                    const int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    const int32_t enc = static_cast<int32_t>(be32(b + 8));
                    if (enc == 0) {
                        if (rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h) return false;
                        const size_t stride = static_cast<size_t>(rw) * 4;
                        row.resize(stride * static_cast<size_t>(rh));
                        if (!rd(s, row.data(), row.size())) return delivered;
                        std::lock_guard<std::mutex> lk(mu_);
                        if (rx + rw <= w_ && ry + rh <= h_)
                            for (int y = 0; y < rh; ++y)
                                std::memcpy(&fb_[(static_cast<size_t>(ry + y) * w_ + rx) * 4], row.data() + static_cast<size_t>(y) * stride, stride);
                        changed = unite(changed, {rx, ry, rw, rh});
                    } else if (enc == -223) {                     // DesktopSize: the head changed its mode
                        w = rw; h = rh;
                        if (w <= 0 || h <= 0) return false;
                        std::lock_guard<std::mutex> lk(mu_);
                        w_ = w; h_ = h;
                        fb_.assign(static_cast<size_t>(w) * h * 4, 0);
                        changed = {0, 0, w, h};
                    } else {
                        return false;                             // never asked for anything else
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    dirty_ = unite(dirty_, changed);
                    have_ = true;
                    ++seq_;
                }
                if (!delivered) failures_.store(0);
                delivered = true;
                ++frames_;
                if (on_frame_) on_frame_();
                if (!request(true)) return delivered;
            } else if (type == 1) {                               // SetColourMapEntries (unused)
                if (!rd(s, b, 5)) return delivered;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!skip.empty() && !rd(s, skip.data(), skip.size())) return delivered;
            } else if (type == 2) {                               // Bell
            } else if (type == 3) {                               // ServerCutText
                if (!rd(s, b, 7)) return delivered;
                const uint32_t len = be32(b + 3);
                if (len > (16u << 20)) return false;
                std::vector<uint8_t> skip(len);
                if (!skip.empty() && !rd(s, skip.data(), skip.size())) return delivered;
            } else {
                return false;
            }
        }
        return true;
    }

    const int port_;
    std::function<void()> on_frame_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::atomic<uintptr_t> sock_{static_cast<uintptr_t>(INVALID_SOCKET)};
    std::atomic<int> failures_{0};
    std::atomic<uint64_t> frames_{0};
    mutable std::mutex mu_;
    std::vector<uint8_t> fb_;      // mu_
    int w_ = 0, h_ = 0;            // mu_
    Rect dirty_;                   // mu_
    uint64_t seq_ = 0;             // mu_
    bool have_ = false;            // mu_: a first update arrived on this connection
};

// ---------------------------------------------------------------- QMP screendump head N

// One screendump after the other while wanted (about 10 a second for a 2560x1440 head, measured): no extra QEMU
// argument needed, but slow and a 11 MB file per frame. The whole frame counts as changed each time.
class ScreendumpSource final : public CanvasFrameSource {
public:
    ScreendumpSource(std::shared_ptr<core::QmpSession> qmp, std::string path, int head, std::function<void()> on_frame)
        : qmp_(std::move(qmp)), path_(std::move(path)), head_(head), on_frame_(std::move(on_frame)) {}
    ~ScreendumpSource() override { stop(); }
    void start() override {
        if (running_.exchange(true)) return;
        thread_ = std::thread([this] { run(); });
    }
    void stop() override {
        running_.store(false);
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    const char* name() const override { return "screendump"; }
    int failures() const override { return failures_.load(); }
    uint64_t frames() const override { return frames_.load(); }
    void want(bool on) override {
        if (wanted_.exchange(on) != on && on) cv_.notify_all();
    }
    bool frame_size(int& w, int& h) const override {
        std::lock_guard<std::mutex> lk(mu_);
        if (w_ <= 0 || h_ <= 0) return false;
        w = w_; h = h_;
        return true;
    }
    bool read(const std::function<void(const View&)>& fn) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (w_ <= 0 || h_ <= 0) return false;
        View v;
        v.px = px_.data(); v.w = w_; v.h = h_; v.bpp = 3; v.seq = seq_;
        v.dirty = seq_ != read_seq_ ? Rect{0, 0, w_, h_} : Rect{};
        read_seq_ = seq_;
        fn(v);
        return true;
    }

private:
    void run() {
        std::vector<uint8_t> px;
        while (running_.load()) {
            {
                std::unique_lock<std::mutex> lk(wait_mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !running_.load() || wanted_.load(); });
            }
            if (!running_.load()) break;
            if (!wanted_.load()) continue;
            const int64_t t0 = steady_ms();
            std::string err;
            if (!qmp_ || !qmp_->capture_screendump_ppm(path_, err, head_) || !load(px)) {
                ++failures_;
                for (int i = 0; i < 6 && running_.load(); ++i) Sleep(50);
                continue;
            }
            failures_.store(0);
            ++frames_;
            if (on_frame_) on_frame_();
            // At most ~20 a second: the next dump starts when this one is done (QEMU writes the file synchronously).
            const int64_t spent = steady_ms() - t0;
            if (spent < 50) Sleep(static_cast<DWORD>(50 - spent));
        }
    }
    bool load(std::vector<uint8_t>& px) {
        std::ifstream f(path_, std::ios::binary);
        if (!f) return false;
        std::string magic;
        int w = 0, h = 0, maxv = 0;
        f >> magic >> w >> h >> maxv;
        f.get();
        if (magic != "P6" || w <= 0 || h <= 0 || w > 16384 || h > 16384 || maxv != 255) return false;
        px.resize(static_cast<size_t>(w) * h * 3);
        f.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size()));
        if (!f) return false;
        std::lock_guard<std::mutex> lk(mu_);
        px_.swap(px);
        w_ = w; h_ = h;
        ++seq_;
        return true;
    }

    std::shared_ptr<core::QmpSession> qmp_;
    const std::string path_;
    const int head_;
    std::function<void()> on_frame_;
    std::atomic<bool> running_{false}, wanted_{false};
    std::thread thread_;
    std::mutex wait_mu_;
    std::condition_variable cv_;
    std::atomic<int> failures_{0};
    std::atomic<uint64_t> frames_{0};
    mutable std::mutex mu_;
    std::vector<uint8_t> px_;      // mu_ (R,G,B)
    int w_ = 0, h_ = 0;            // mu_
    uint64_t seq_ = 0, read_seq_ = 0;   // mu_
};

}  // namespace

std::unique_ptr<CanvasFrameSource> make_vnc_source(int port, std::function<void()> on_frame) {
    return std::make_unique<VncSource>(port, std::move(on_frame));
}

std::unique_ptr<CanvasFrameSource> make_screendump_source(std::shared_ptr<core::QmpSession> qmp, std::string ppm_path, int head,
                                                          std::function<void()> on_frame) {
    return std::make_unique<ScreendumpSource>(std::move(qmp), std::move(ppm_path), head, std::move(on_frame));
}

bool canvas_vnc_listening(int port) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;   // localhost: refused at once when nobody listens
        closesocket(s);
    }
    WSACleanup();
    return ok;
}

// ---------------------------------------------------------------- controller

CanvasController::CanvasController(Deps deps) : deps_(std::move(deps)), machine_(canvas::Mode::Off) {}

CanvasController::~CanvasController() { stop(); }

void CanvasController::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this] { run(); });
}

void CanvasController::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_.store(false);
        kicked_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void CanvasController::update(std::vector<canvas::WinFacts> wins, bool active, uint32_t busy_wid, bool pointer_busy) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        wins_ = std::move(wins);
        if (active && !was_active_) machine_.reset(steady_ms());     // window mode (re)started: a degraded canvas may try again
        was_active_ = active;
        active_ = active;
        busy_wid_ = busy_wid;
        pointer_busy_ = pointer_busy;
        if (settings_.mode == canvas::Mode::Off && !machine_.plugged()) return;   // nothing to do: no wake-up
        kicked_ = true;
    }
    cv_.notify_all();
}

canvas::Settings CanvasController::settings() const { std::lock_guard<std::mutex> lk(mu_); return settings_; }
canvas::State CanvasController::state() const { std::lock_guard<std::mutex> lk(mu_); return machine_.state(); }
bool CanvasController::plugged() const { std::lock_guard<std::mutex> lk(mu_); return machine_.plugged(); }
int64_t CanvasController::freeze_until() const { std::lock_guard<std::mutex> lk(mu_); return machine_.freeze_until(); }

std::optional<canvas::Rect> CanvasController::canvas_bounds() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!machine_.plugged() || canvas_idx_ < 0) return std::nullopt;
    return displays_[static_cast<size_t>(canvas_idx_)].bounds;
}

bool CanvasController::on_canvas_display(const canvas::Rect& r) const {
    std::lock_guard<std::mutex> lk(mu_);
    return machine_.plugged() && canvas_idx_ >= 0 && canvas::contains(displays_[static_cast<size_t>(canvas_idx_)].bounds, r);
}

bool CanvasController::routed(uint32_t wid, const canvas::Rect& r) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (machine_.state() != canvas::State::Ready || canvas_idx_ < 0 || !frame_ok_) return false;
    if (!canvas::contains(displays_[static_cast<size_t>(canvas_idx_)].bounds, r)) return false;
    // A window WSM arranged: only once it sits in its slot and nothing of another app covers it. Anything else wholly on
    // the canvas display (its menus, sheets, popovers, a window macOS opened there): its pixels are only there.
    return planner_.assigned(wid) ? planner_.clean(wid) : true;
}

bool CanvasController::moving(uint32_t wid) const {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t now = steady_ms();
    if (planner_.moving(wid, now)) return true;
    auto it = homing_.find(wid);
    return it != homing_.end() && now < it->second;
}

std::optional<canvas::Rect> CanvasController::resize_target(uint32_t wid, int x, int y, int w, int h) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (machine_.state() != canvas::State::Ready || canvas_idx_ < 0 || !planner_.assigned(wid)) return std::nullopt;
    const canvas::Rect area = canvas::visible_area(displays_[static_cast<size_t>(canvas_idx_)]);
    return canvas::clamp_place({x, y, w, h}, area);
}

CanvasController::PointerStep CanvasController::pointer(int gx, int gy) {
    std::lock_guard<std::mutex> lk(mu_);
    PointerStep p;
    if (!machine_.plugged() || canvas_idx_ < 0 || displays_.size() < 2) { pointer_.unknown(); return p; }
    const auto s = pointer_.to(displays_, gx, gy);
    if (s.display < 0) return p;
    p.use = true; p.warp = s.warp; p.ax = s.ax; p.ay = s.ay; p.nudge_x = s.nudge_x;
    const canvas::Rect& b = displays_[static_cast<size_t>(s.display)].bounds;
    p.wx = std::clamp(gx, b.x, b.right() - 1);
    p.wy = std::clamp(gy, b.y, b.bottom() - 1);
    return p;
}

bool CanvasController::warp(int gx, int gy) {
    if (deps_.winshot && deps_.winshot->warp(gx, gy, 250)) { ++warps_; return true; }
    ++warp_fail_;
    std::lock_guard<std::mutex> lk(mu_);
    pointer_.unknown();          // the next event tries again
    return false;
}

bool CanvasController::crop(std::vector<CropReq>& reqs) {
    last_crop_ms_.store(steady_ms());
    canvas::Display d;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (machine_.state() != canvas::State::Ready || canvas_idx_ < 0) return false;
        d = displays_[static_cast<size_t>(canvas_idx_)];
    }
    // Forget the geometry of windows not asked for this round: when they come back they are cropped whole.
    for (auto it = crop_geom_.begin(); it != crop_geom_.end();) {
        bool asked = false;
        for (const CropReq& q : reqs) asked |= q.wid == it->first;
        it = asked ? std::next(it) : crop_geom_.erase(it);
    }
    bool usable = false;
    std::lock_guard<std::mutex> sl(src_mu_);
    if (!source_) return false;
    source_->want(true);
    source_->read([&](const CanvasFrameSource::View& v) {
        if (!canvas::frame_matches(d, v.w, v.h)) return;
        usable = true;
        ++crop_seq_;
        for (CropReq& q : reqs) {
            const canvas::Crop c = canvas::crop_in_frame(q.r, d, v.w, v.h);
            if (!c.ok) continue;
            const Rect cr{c.x, c.y, c.w, c.h};
            auto g = crop_geom_.find(q.wid);
            const bool same = g != crop_geom_.end() && g->second == cr;
            if (!q.force && same && !canvas::overlaps(v.dirty, cr)) continue;   // nothing changed there
            crop_geom_[q.wid] = cr;
            q.pw = c.w; q.ph = c.h; q.density = d.scale;
            q.px.resize(static_cast<size_t>(c.w) * c.h * 4);
            const size_t out_stride = static_cast<size_t>(c.w) * 4;
            for (int row = 0; row < c.h; ++row) {
                const uint8_t* s = v.px + (static_cast<size_t>(c.y + row) * v.w + c.x) * v.bpp;
                uint8_t* o = &q.px[static_cast<size_t>(row) * out_stride];
                if (v.bpp == 4) {
                    std::memcpy(o, s, out_stride);
                    for (int i = 0; i < c.w; ++i) o[i * 4 + 3] = 255;
                } else {
                    for (int i = 0; i < c.w; ++i, s += 3, o += 4) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255; }
                }
            }
            q.got = true;
        }
    });
    return usable;
}

void CanvasController::reload_settings(int64_t now) {
    if (now - settings_read_ms_ < 2000) return;
    settings_read_ms_ = now;
    canvas::Settings s;
    if (!deps_.settings_file.empty()) {
        std::ifstream f(deps_.settings_file, std::ios::binary);
        if (f) {
            std::stringstream ss;
            ss << f.rdbuf();
            canvas::Settings parsed;
            if (canvas::from_json(ss.str(), canvas::Settings{}, parsed)) s = parsed;
        }
    }
    // WSM_CANVAS=off|auto|on overrides the file (tests on the PC without touching the settings).
    char env[16]{};
    if (GetEnvironmentVariableA("WSM_CANVAS", env, sizeof(env)) > 0)
        if (auto m = canvas::parse_mode(env)) s.mode = *m;
    if (deps_.single_head && deps_.single_head()) s.mode = canvas::Mode::Off;   // no head 1 to plug in or read
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!(s == settings_)) {
            changed = true;
            settings_ = s;
            machine_.set_mode(s.mode);
            machine_.reset(now);
        }
    }
    if (changed) log("settings " + canvas::to_json(s));
}

bool CanvasController::do_plug(std::string& err) {
    if (!deps_.qmp) { err = "no QMP connection"; return false; }
    std::string r;
    bool dc = false;
    if (!deps_.qmp(canvas::qom_get_cmd("display-changes"), r)) { err = "QMP did not answer (qom-get display-changes)"; return false; }
    if (!canvas::parse_return_bool(r, dc)) { err = "qom-get display-changes: " + r.substr(0, 160); return false; }
    if (!dc) { err = "display-changes is false (the Mac's display driver has not taken the feature yet)"; return false; }
    long cur = 0;
    if (!deps_.qmp(canvas::qom_get_cmd("connected"), r) || !canvas::parse_return_int(r, cur) || cur < 0) {
        err = "qom-get connected: " + r.substr(0, 160);
        return false;
    }
    const uint32_t mask = canvas::plug_mask(static_cast<uint32_t>(cur));
    if (canvas::head_connected(static_cast<uint32_t>(cur))) { log("display 1 was already connected (mask " + std::to_string(cur) + ")"); return true; }
    if (!deps_.qmp(canvas::qom_set_connected_cmd(mask), r) || r.find("\"error\"") != std::string::npos) {
        err = "qom-set connected " + std::to_string(mask) + ": " + r.substr(0, 160);
        return false;
    }
    log("plugged display 1 (connected " + std::to_string(cur) + " -> " + std::to_string(mask) + ")");
    return true;
}

void CanvasController::ask_displays() {
    if (!deps_.winshot) return;
    std::vector<winshot::DisplayInfo> ds;
    deps_.winshot->displays(ds, 1500);       // the answer lands in last_displays() too (read by the loop)
}

void CanvasController::ensure_source() {
    {
        std::lock_guard<std::mutex> sl(src_mu_);
        if (source_) return;
    }
    canvas::Settings s;
    { std::lock_guard<std::mutex> lk(mu_); s = settings_; }
    const bool listening = s.source != canvas::SourceKind::Screendump && canvas_vnc_listening(canvas::kVncPortHead1);
    const canvas::SourceKind kind = canvas::choose_source(s.source, listening, vnc_failures_);
    auto kick = deps_.kick;
    std::unique_ptr<CanvasFrameSource> src = kind == canvas::SourceKind::Vnc
        ? make_vnc_source(canvas::kVncPortHead1, kick)
        : make_screendump_source(deps_.cap_qmp, deps_.ppm_path, 1, kick);
    src->want(true);
    src->start();
    log(std::string("frame source: ") + src->name() + (kind == canvas::SourceKind::Vnc ? " (127.0.0.1:5916)" : " (QMP screendump head 1)") +
        (s.source == canvas::SourceKind::Auto && !listening ? "; VNC head 1 is not listening (the VM was started without it)" : ""));
    std::lock_guard<std::mutex> sl(src_mu_);
    source_ = std::move(src);
    source_kind_ = kind;
}

bool CanvasController::check_frame() {
    canvas::Display d;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (canvas_idx_ < 0) return false;
        d = displays_[static_cast<size_t>(canvas_idx_)];
    }
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> sl(src_mu_);
        if (!source_ || !source_->frame_size(w, h)) return false;
    }
    return canvas::frame_matches(d, w, h);
}

bool CanvasController::execute(const canvas::Move& mv, int timeout_ms) {
    if (!deps_.winshot) return false;
    bool ok = false;
    canvas::Rect actual;
    std::string why;
    if (mv.kind == canvas::Move::ExitFullscreen) {
        ok = deps_.winshot->set_fullscreen(mv.wid, false, &why, std::max(timeout_ms, 3500));
    } else {
        WinshotClient::Placed got;
        ok = deps_.winshot->place(mv.wid, mv.to.x, mv.to.y, mv.to.w, mv.to.h, got, &why, timeout_ms);
        if (ok) actual = {got.x, got.y, got.w, got.h};
    }
    if (ok) ++placed_;
    const char* kind = mv.kind == canvas::Move::Place ? "place" : mv.kind == canvas::Move::Home ? "home" : "exit-fullscreen";
    std::ostringstream m;
    m << kind << " " << mv.wid << " -> " << mv.to.x << "," << mv.to.y << " " << mv.to.w << "x" << mv.to.h;
    if (ok && mv.kind != canvas::Move::ExitFullscreen) m << ": got " << actual.x << "," << actual.y << " " << actual.w << "x" << actual.h;
    if (!ok) m << ": failed (" << why << ")";
    log(m.str());
    std::lock_guard<std::mutex> lk(mu_);
    planner_.placed(mv.wid, mv, ok, actual, steady_ms());
    if (mv.kind == canvas::Move::ExitFullscreen) planner_.forget_state(mv.wid);
    return ok;
}

void CanvasController::plan_and_place(int64_t now) {
    std::vector<canvas::WinFacts> wins;
    canvas::Planner::Inputs in;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (canvas_idx_ < 0) return;
        wins = wins_;
        const canvas::Display& cd = displays_[static_cast<size_t>(canvas_idx_)];
        const int mi = canvas::main_index(displays_);
        in.area = canvas::visible_area(cd);
        in.canvas_bounds = cd.bounds;
        in.home = mi >= 0 ? canvas::visible_area(displays_[static_cast<size_t>(mi)]) : canvas::Rect{};
        in.gap = settings_.gap;
        in.busy_wid = busy_wid_;
        in.pointer_busy = pointer_busy_;
    }
    // WINSTATE for new windows (a few per round; each answer takes tens of ms on the helper's queue).
    std::vector<uint32_t> ask;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const canvas::WinFacts& w : wins) {
            // A window that fills the canvas display may have gone fullscreen: ask again (every 2 s at most).
            if (w.r == in.canvas_bounds && now - fs_check_[w.wid] > 2000) { fs_check_[w.wid] = now; planner_.forget_state(w.wid); }
            auto r = state_retry_.find(w.wid);
            if (r != state_retry_.end() && now >= r->second) { planner_.forget_state(w.wid); state_retry_.erase(r); }
        }
        ask = planner_.need_state(wins, 4);
    }
    for (uint32_t wid : ask) {
        if (!running_.load()) return;
        winshot::WinStateReply st;
        std::string why;
        canvas::WinState ws;
        if (deps_.winshot && deps_.winshot->winstate(wid, st, &why, 2000)) {
            ws.fullscreen = st.fullscreen; ws.minimized = st.minimized; ws.modal = st.modal; ws.role = st.role;
            state_tries_.erase(wid);
        } else {
            // Unknown: the window stays on the existing path; asked again after 10 s, 3 times at most.
            ws.role = "unknown";
            if (++state_tries_[wid] < 3) state_retry_[wid] = now + 10000;
            log("winstate " + std::to_string(wid) + ": " + why);
        }
        std::lock_guard<std::mutex> lk(mu_);
        planner_.set_state(wid, ws);
    }
    // Forget bookkeeping of windows that are gone.
    auto present = [&](uint32_t wid) { for (const auto& w : wins) if (w.wid == wid) return true; return false; };
    for (auto* m : {&state_retry_, &fs_check_}) for (auto it = m->begin(); it != m->end();) it = present(it->first) ? std::next(it) : m->erase(it);
    for (auto it = state_tries_.begin(); it != state_tries_.end();) it = present(it->first) ? std::next(it) : state_tries_.erase(it);

    std::vector<canvas::Move> moves;
    {
        std::lock_guard<std::mutex> lk(mu_);
        moves = planner_.plan(now, wins, in);
    }
    for (const canvas::Move& mv : moves) {
        if (!running_.load()) return;
        execute(mv, 2000);
    }
}

void CanvasController::do_teardown(const char* why) {
    const int64_t t0 = steady_ms();
    log(std::string("teardown: ") + why);
    std::vector<canvas::Move> back;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (canvas_idx_ >= 0) {
            const canvas::Display& cd = displays_[static_cast<size_t>(canvas_idx_)];
            const int mi = canvas::main_index(displays_);
            const canvas::Rect home = mi >= 0 ? canvas::visible_area(displays_[static_cast<size_t>(mi)]) : canvas::Rect{};
            back = planner_.teardown(wins_, cd.bounds, home);
            // Every window still on the canvas display moves now (put back here, or by macOS at the unplug): its
            // Windows window must stay where it is meanwhile.
            for (const canvas::WinFacts& w : wins_)
                if (canvas::overlaps(cd.bounds, w.r)) homing_[w.wid] = t0 + 8000;
        }
    }
    // Bounded: a few seconds at most whatever the helper does (WSM may be exiting).
    for (const canvas::Move& mv : back) {
        if (steady_ms() - t0 > 4000) { log("teardown: out of time, macOS moves the rest at the unplug"); break; }
        execute(mv, 1000);
    }
    std::unique_ptr<CanvasFrameSource> src;
    canvas::SourceKind kind;
    {
        std::lock_guard<std::mutex> sl(src_mu_);
        src = std::move(source_);
        kind = source_kind_;
    }
    if (src) {
        if (kind == canvas::SourceKind::Vnc && src->failures() >= canvas::Machine::kMaxSourceFailures) vnc_failures_ = 3;
        src->stop();
    }
    std::string r;
    long cur = 0;
    if (deps_.qmp && deps_.qmp(canvas::qom_get_cmd("connected"), r) && canvas::parse_return_int(r, cur) && cur >= 0) {
        if (canvas::head_connected(static_cast<uint32_t>(cur))) {
            const uint32_t mask = canvas::unplug_mask(static_cast<uint32_t>(cur));
            if (deps_.qmp(canvas::qom_set_connected_cmd(mask), r) && r.find("\"error\"") == std::string::npos)
                log("unplugged display 1 (connected " + std::to_string(cur) + " -> " + std::to_string(mask) + ")");
            else
                log("unplug failed: " + r.substr(0, 160));
        }
    } else {
        log("unplug: QMP did not answer (a stale plug is harmless: it does not survive a VM restart)");
    }
    const int64_t now = steady_ms();
    std::lock_guard<std::mutex> lk(mu_);
    machine_.plugged(false, now);
    planner_.clear();
    pointer_.unknown();
    displays_.clear();
    canvas_idx_ = -1;
    frame_ok_ = false;
}

void CanvasController::run() {
    while (running_.load()) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return kicked_ || !running_.load(); });
            kicked_ = false;
        }
        if (!running_.load()) break;
        const int64_t now = steady_ms();
        reload_settings(now);

        canvas::Facts f;
        bool plugged = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            f.want = settings_.mode != canvas::Mode::Off && active_;
            plugged = machine_.plugged();
            for (auto it = homing_.begin(); it != homing_.end();) it = now >= it->second ? homing_.erase(it) : std::next(it);
            if (!f.want && !plugged && machine_.state() == canvas::State::Off) continue;   // idle: nothing to look at
        }
        f.helper_ok = deps_.winshot && deps_.winshot->canvas() && deps_.winshot->ax();
        f.plug_failed = plug_failed_;
        f.plug_error = plug_error_;

        // The newest DISPLAYS (asked, or reported by the helper on a change): the canvas display and its geometry.
        if (f.helper_ok && plugged) {
            const auto infos = deps_.winshot->last_displays();
            {
                std::vector<canvas::Display> ds;
                for (const auto& i : infos) ds.push_back({i.id, {i.x, i.y, i.w, i.h}, i.scale, i.main});
                std::lock_guard<std::mutex> lk(mu_);
                if (ds != displays_) {
                    displays_ = ds;
                    canvas_idx_ = canvas::canvas_index(displays_);
                    pointer_.unknown();
                    std::ostringstream m;
                    m << "displays:";
                    for (const auto& d : ds) m << " [" << d.id << " " << d.bounds.x << "," << d.bounds.y << " " << d.bounds.w << "x" << d.bounds.h << " @" << d.scale << (d.main ? " main" : "") << "]";
                    m << (canvas_idx_ >= 0 ? " canvas=" + std::to_string(canvas_idx_) : std::string(" (no canvas display)"));
                    log(m.str());
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            const int mi = canvas::main_index(displays_);
            f.geometry_ok = plugged && canvas_idx_ >= 0 && mi >= 0 &&
                            std::abs(displays_[static_cast<size_t>(canvas_idx_)].scale - displays_[static_cast<size_t>(mi)].scale) < 0.01;
        }
        // Auto: a VNC head-1 source that keeps failing is replaced by screendumps right away.
        {
            std::unique_ptr<CanvasFrameSource> old;
            canvas::Settings s;
            { std::lock_guard<std::mutex> lk(mu_); s = settings_; }
            {
                std::lock_guard<std::mutex> sl(src_mu_);
                if (source_ && source_kind_ == canvas::SourceKind::Vnc && s.source == canvas::SourceKind::Auto &&
                    source_->failures() >= canvas::Machine::kMaxSourceFailures)
                    old = std::move(source_);
            }
            if (old) {
                log("VNC head 1 failed " + std::to_string(old->failures()) + " times: switching to screendumps");
                vnc_failures_ = 3;
                old->stop();
                if (plugged) ensure_source();
            }
        }
        const bool frame = plugged && f.geometry_ok && check_frame();
        {
            canvas::State st;
            { std::lock_guard<std::mutex> lk(mu_); st = machine_.state(); }
            // Lock order: mu_ is never taken while src_mu_ is held.
            std::lock_guard<std::mutex> sl(src_mu_);
            f.source_failures = source_ ? source_->failures() : 0;
            if (source_) source_->want(st == canvas::State::WaitDisplays || steady_ms() - last_crop_ms_.load() < 1000);
        }
        f.frame_ok = frame;

        canvas::Action a;
        canvas::State before;
        {
            std::lock_guard<std::mutex> lk(mu_);
            frame_ok_ = frame;
            before = machine_.state();
            a = machine_.step(now, f);
            if (machine_.state() != before) log(std::string("state ") + canvas::state_name(before) + " -> " + canvas::state_name(machine_.state()) + ": " + machine_.why());
        }
        switch (a) {
            case canvas::Action::Plug: {
                plug_failed_ = false;
                plug_error_.clear();
                std::string err;
                if (do_plug(err)) {
                    std::lock_guard<std::mutex> lk(mu_);
                    machine_.plugged(true, steady_ms());
                } else {
                    plug_failed_ = true;
                    plug_error_ = err;
                    log("plug failed: " + err);
                }
                std::lock_guard<std::mutex> lk(mu_);
                kicked_ = true;                            // the next step sees the result at once
                break;
            }
            case canvas::Action::AskDisplays:
                ask_displays();
                ensure_source();
                break;
            case canvas::Action::Teardown: {
                std::string why;
                { std::lock_guard<std::mutex> lk(mu_); why = machine_.why(); }
                do_teardown(why.c_str());
                break;
            }
            case canvas::Action::None:
                if (machine_state_ready()) plan_and_place(now);
                break;
        }
    }
    // Leaving (window mode stopped, WSM exiting): the windows back on display 0 and display 1 unplugged.
    bool plugged = false;
    { std::lock_guard<std::mutex> lk(mu_); plugged = machine_.plugged(); }
    if (plugged) do_teardown("stopping");
    std::unique_ptr<CanvasFrameSource> src;
    { std::lock_guard<std::mutex> sl(src_mu_); src = std::move(source_); }
    if (src) src->stop();
}

bool CanvasController::machine_state_ready() const {
    std::lock_guard<std::mutex> lk(mu_);
    return machine_.state() == canvas::State::Ready;
}

std::string CanvasController::state_json() const {
    std::ostringstream o;
    std::lock_guard<std::mutex> lk(mu_);
    o << "{\"settings\":" << canvas::to_json(settings_) << ",\"state\":\"" << canvas::state_name(machine_.state()) << "\",\"why\":\""
      << esc(machine_.why()) << "\",\"plugged\":" << (machine_.plugged() ? "true" : "false") << ",\"active\":" << (active_ ? "true" : "false")
      << ",\"frame_ok\":" << (frame_ok_ ? "true" : "false") << ",\"displays\":[";
    for (size_t i = 0; i < displays_.size(); ++i) {
        const auto& d = displays_[i];
        o << (i ? "," : "") << "{\"id\":" << d.id << ",\"x\":" << d.bounds.x << ",\"y\":" << d.bounds.y << ",\"w\":" << d.bounds.w
          << ",\"h\":" << d.bounds.h << ",\"scale\":" << d.scale << ",\"main\":" << (d.main ? "true" : "false")
          << ",\"canvas\":" << (static_cast<int>(i) == canvas_idx_ ? "true" : "false") << "}";
    }
    o << "],\"windows\":[";
    bool first = true;
    for (const auto& w : wins_) {
        if (w.layer != 0) continue;
        o << (first ? "" : ",") << "{\"wid\":" << w.wid << ",\"owner\":\"" << esc(w.owner) << "\",\"assigned\":"
          << (planner_.assigned(w.wid) ? "true" : "false") << ",\"clean\":" << (planner_.clean(w.wid) ? "true" : "false") << ",\"why\":\""
          << esc(planner_.why(w.wid)) << "\"}";
        first = false;
    }
    o << "],\"unplaced\":" << planner_.unplaced().size() << ",\"placed\":" << placed_.load() << ",\"warps\":" << warps_.load()
      << ",\"warp_failures\":" << warp_fail_.load();
    {
        std::lock_guard<std::mutex> sl(src_mu_);
        if (source_)
            o << ",\"source\":{\"kind\":\"" << source_->name() << "\",\"frames\":" << source_->frames() << ",\"failures\":" << source_->failures() << "}";
        else
            o << ",\"source\":null";
    }
    o << "}";
    return o.str();
}

}  // namespace wsm::runtime
