#include "wsm/winshot_client.hpp"
#include "wsm/child_processes.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace wsm::runtime {

namespace {

constexpr uint32_t kMagic = 0x54485357u;   // 'WSHT'
constexpr uint32_t kMaxPayload = 64u * 1024 * 1024;

struct Hdr { uint32_t magic, wid, width, height, stride, format, seq, payload; };
static_assert(sizeof(Hdr) == 32, "wsm_winshot frame header is 32 bytes");

bool recv_exact(SOCKET s, void* buf, size_t n) {
    char* p = static_cast<char*>(buf);
    while (n) {
        int r = recv(s, p, static_cast<int>(std::min<size_t>(n, 1u << 20)), 0);
        if (r <= 0) return false;
        p += r; n -= static_cast<size_t>(r);
    }
    return true;
}

SOCKET invalid() { return INVALID_SOCKET; }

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
    if (!running_.exchange(false)) return;
    if (sock_ != static_cast<uintptr_t>(invalid())) closesocket(static_cast<SOCKET>(sock_));
    close_tunnel();
    if (thread_.joinable()) thread_.join();
}

void WinshotClient::close_tunnel() {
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
    tunnel_proc_ = pi.hProcess;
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
    }
    if (usable_.load()) send_line(line);
}

bool WinshotClient::send_line(const std::string& line) {
    std::lock_guard<std::mutex> lk(send_mu_);
    const uintptr_t s = sock_;
    if (s == static_cast<uintptr_t>(invalid())) return false;
    const char* p = line.data();
    size_t n = line.size();
    while (n) {
        int r = send(static_cast<SOCKET>(s), p, static_cast<int>(n), 0);
        if (r <= 0) return false;
        p += r; n -= static_cast<size_t>(r);
    }
    return true;
}

void WinshotClient::resend_subscription() {
    std::string line;
    { std::lock_guard<std::mutex> lk(mu_); line = last_sub_; }
    send_line("FULL\n");
    if (!line.empty()) send_line(line);
}

bool WinshotClient::serving(uint32_t wid) const {
    if (!usable_.load()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(wid);
    return it != slots_.end() && it->second.ok;
}

bool WinshotClient::take(uint32_t wid, Frame& out) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(wid);
    if (it == slots_.end() || !it->second.ok || !it->second.fresh) return false;
    out = std::move(it->second.frame);
    it->second.taken_seq = out.seq;
    it->second.fresh = false;
    return true;
}

std::string WinshotClient::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t ok = 0;
    for (auto& [w, s] : slots_) ok += s.ok ? 1 : 0;
    return std::string("usable=") + (usable_.load() ? "1" : "0") + " windows=" + std::to_string(slots_.size()) +
           " serving=" + std::to_string(ok) + " hello=\"" + hello_ + "\"";
}

void WinshotClient::run() {
    while (running_.load()) {
        uint16_t port = 0;
        if (!open_tunnel(port)) { log_("winshot: cannot start ssh tunnel"); Sleep(3000); continue; }
        // The tunnel needs a moment (ssh handshake); retry the TCP connect while it lives.
        SOCKET s = INVALID_SOCKET;
        for (int i = 0; i < 40 && running_.load(); ++i) {
            if (WaitForSingleObject(static_cast<HANDLE>(tunnel_proc_), 0) == WAIT_OBJECT_0) break;
            s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(port);
            if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
                // ssh accepts the forward before the guest end is reachable; a dead helper closes at once.
                // Real liveness is the HELLO frame below.
                break;
            }
            closesocket(s); s = INVALID_SOCKET;
            Sleep(250);
        }
        if (s == INVALID_SOCKET) { close_tunnel(); Sleep(3000); continue; }
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        sock_ = static_cast<uintptr_t>(s);

        bool got_hello = false;
        for (;;) {
            Hdr h{};
            if (!recv_exact(s, &h, sizeof(h)) || h.magic != kMagic || h.payload > kMaxPayload) break;
            if (h.format == 1) {                         // control text
                std::string text(h.payload, '\0');
                if (h.payload && !recv_exact(s, text.data(), h.payload)) break;
                if (text.rfind("HELLO", 0) == 0) {
                    const bool granted = text.find("perm=granted") != std::string::npos;
                    { std::lock_guard<std::mutex> lk(mu_); hello_ = text; }
                    if (!got_hello || granted != usable_.load()) log_("winshot: " + text);
                    got_hello = true;
                    usable_.store(granted);
                    if (granted) resend_subscription();
                    else { std::lock_guard<std::mutex> lk(mu_); for (auto& [w, sl] : slots_) sl.ok = false; }
                    if (on_activity_) on_activity_();
                }
                continue;
            }
            std::vector<uint8_t> px(h.payload);
            if (h.payload && !recv_exact(s, px.data(), h.payload)) break;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = slots_.find(h.wid);
                if (it == slots_.end()) continue;        // not (or no longer) subscribed
                Slot& sl = it->second;
                if (h.width == 0 || h.height == 0) { sl.ok = false; sl.fresh = false; }
                else if (h.format == 0 && h.stride == h.width * 4u && h.payload == h.stride * h.height) {
                    sl.frame.w = static_cast<int>(h.width); sl.frame.h = static_cast<int>(h.height);
                    sl.frame.seq = h.seq; sl.frame.bgra = std::move(px);
                    sl.ok = true; sl.fresh = true;
                }
            }
            if (on_activity_) on_activity_();
        }
        usable_.store(false);
        sock_ = static_cast<uintptr_t>(invalid());
        closesocket(s);
        close_tunnel();
        { std::lock_guard<std::mutex> lk(mu_); for (auto& [w, sl] : slots_) { sl.ok = false; sl.fresh = false; } }
        if (on_activity_) on_activity_();             // fall back to the crop path now
        if (running_.load()) { log_("winshot: connection lost, retrying"); Sleep(2000); }
    }
}

} // namespace wsm::runtime
