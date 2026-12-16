#pragma once
// Wake on connect: a loopback TCP proxy in front of a port that reaches the Mac (a QEMU NAT forward, for example).
// A phone or another PC opens the address (through `tailscale serve`, which points at this proxy); if the Mac is
// frozen the proxy resumes it, if it is off the proxy starts it, and the connection is passed through once the Mac
// answers. A browser that arrives while the Mac boots gets a small "Waking the Mac" page that reloads itself.
// A request or traffic keeps the Mac counted as in use for a while, so the idle freeze never cuts a phone off or a boot short.
#include "wsm/wake_policy.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

enum class WakeState { Ready, Frozen, Off };   // what the Mac is right now: answering, frozen (paused) or not running/booting

// Pure part (tested): "3776:3775" or "3776:3775 T3 Code (Beta)" lines -> {listen, target}. Ports 1024..65535, listen != target, '#' comments.
struct WakeRoute { int listen = 0; int target = 0; std::string app; };   // app: the Mac app to open when nothing answers on the target (optional)
inline std::vector<WakeRoute> parse_wake_routes(const std::string& text) {
    std::vector<WakeRoute> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos); if (e == std::string::npos) e = text.size();
        std::string ln = text.substr(pos, e - pos); pos = e + 1;
        const size_t h = ln.find('#'); if (h != std::string::npos) ln.erase(h);
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ' || ln.back() == '\t')) ln.pop_back();
        while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\t')) ln.erase(0, 1);
        const size_t c = ln.find(':');
        if (c == std::string::npos) continue;
        auto num = [](std::string s) { while (!s.empty() && s.back() == ' ') s.pop_back(); while (!s.empty() && s.front() == ' ') s.erase(0, 1); if (s.empty() || s.size() > 5) return 0; for (char ch : s) if (ch < '0' || ch > '9') return 0; return std::stoi(s); };
        WakeRoute r; r.listen = num(ln.substr(0, c));
        std::string rest = ln.substr(c + 1); while (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        const size_t sp = rest.find(' ');
        r.target = num(rest.substr(0, sp));
        if (sp != std::string::npos) { r.app = rest.substr(sp + 1); while (!r.app.empty() && r.app.front() == ' ') r.app.erase(0, 1); }
        if (r.app.find_first_of("'\"\\$`;&|<>") != std::string::npos) continue;   // goes into a shell word
        if (r.listen < 1024 || r.listen > 65535 || r.target < 1024 || r.target > 65535 || r.listen == r.target) continue;
        bool dup = false; for (const auto& x : out) if (x.listen == r.listen) dup = true;
        if (!dup) out.push_back(r);
    }
    return out;
}

// True when the first bytes look like an HTTP request (a browser can be shown a "waking" page; other protocols just wait).
inline bool looks_like_http(const char* b, int n) {
    static const char* const verbs[] = {"GET ", "POST ", "HEAD ", "PUT ", "DELETE ", "OPTIONS ", "PATCH "};
    for (const char* v : verbs) { const int l = static_cast<int>(std::char_traits<char>::length(v)); if (n >= l && std::char_traits<char>::compare(b, v, l) == 0) return true; }
    return false;
}

inline std::string waking_page() {
    const std::string body = "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<meta http-equiv=refresh content=5><title>Waking the Mac</title>"
        "<body style='font:16px system-ui;background:#111;color:#eee;display:grid;place-items:center;height:100vh;margin:0'>"
        "<div style='text-align:center'><h2>Waking the Mac…</h2><p>This page reloads by itself.</p></div>";
    return "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/html; charset=utf-8\r\nRetry-After: 5\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}

inline std::string wake_page(const char* status, const std::string& title, const std::string& line, bool refresh) {
    const std::string body = std::string("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>") +
        (refresh ? "<meta http-equiv=refresh content=5>" : "") + "<title>" + title + "</title>"
        "<body style='font:16px system-ui;background:#111;color:#eee;display:grid;place-items:center;height:100vh;margin:0'>"
        "<div style='text-align:center'><h2>" + title + "</h2><p>" + line + "</p></div>";
    return std::string("HTTP/1.1 ") + status + "\r\nContent-Type: text/html; charset=utf-8\r\nRetry-After: 5\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}
inline std::string approval_page(const std::string& who) { return wake_page("503 Service Unavailable", "Waiting for approval", "The Mac is asleep. Allow " + who + " to wake it in WSM on the PC (Network page). This page checks again by itself.", true); }
inline std::string refused_page() { return wake_page("403 Forbidden", "Not allowed", "This device may not wake the Mac.", false); }

class WakeProxy {
public:
    struct Hooks {
        std::function<WakeState()> state;     // current state of the Mac
        std::function<void()> resume;         // unfreeze (fast)
        std::function<void()> start;          // boot it (slow; the proxy runs this on its own thread, once at a time)
        std::function<bool()> guest_ready;    // the guest answers (booted and connected)
        std::function<WakeDecision(int listen_port, const std::string& who, const std::string& app)> decide;   // may this caller wake the Mac?
        std::function<void(const std::string&)> launch;   // open this Mac app (the route's app) when nothing answers on its port
    };
    ~WakeProxy() { stop(); }

    void start(const std::vector<WakeRoute>& routes, Hooks h) {
        hooks_ = std::move(h);
        for (const auto& r : routes) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) continue;
            sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(r.listen)); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 32) != 0) { closesocket(s); continue; }
            { std::lock_guard<std::mutex> l(mu_); socks_.push_back(s); }
            threads_.emplace_back([this, s, r] { accept_loop(s, r.listen, r.target, r.app); });
        }
    }
    void stop() {
        stopping_ = true;
        { std::lock_guard<std::mutex> l(mu_); for (SOCKET s : socks_) closesocket(s); socks_.clear(); }
        for (auto& t : threads_) if (t.joinable()) t.join();
        threads_.clear();
    }
    // The Mac is in use by a remote client: a connection, a request that woke it or bytes within the last `window_ms`.
    bool busy_within(int64_t window_ms) const {
        const int64_t last = last_data_ms_.load();       // set by every connection, every waking request and every byte
        return last != 0 && now_ms() - last < window_ms;
    }
    int active() const { return active_.load(); }

private:
    static int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    void accept_loop(SOCKET ls, int listen_port, int target, const std::string& app) {
        while (!stopping_) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            std::thread([this, c, listen_port, target, app] { serve(c, listen_port, target, app); }).detach();
        }
    }

    // One client: get the Mac awake, then pipe bytes both ways.
    void serve(SOCKET c, int listen_port, int target, const std::string& app) {
        ++active_;
        struct Guard { WakeProxy* p; SOCKET c; ~Guard() { closesocket(c); --p->active_; } } guard{this, c};
        const std::string head = peek_head(c);
        const bool http = looks_like_http(head.data(), static_cast<int>(head.size()));
        const std::string who = http ? wake_caller(head) : std::string("unknown");
        bool decided = false;
        const int64_t t0 = now_ms();
        for (;;) {
            if (stopping_) return;
            const WakeState st = hooks_.state();
            if (st != WakeState::Ready && !decided && hooks_.decide) {       // waking the Mac needs a yes
                const WakeDecision d = hooks_.decide(listen_port, who, app);
                if (d == WakeDecision::Deny) { if (http) reply(c, refused_page()); return; }
                if (d == WakeDecision::Pending) { if (http) reply(c, approval_page(who)); return; }
                decided = true;
            }
            last_data_ms_ = now_ms();      // only a caller that may use the Mac keeps it counted as in use
            if (st == WakeState::Frozen) { hooks_.resume(); std::this_thread::sleep_for(std::chrono::milliseconds(300)); continue; }
            if (st == WakeState::Off) { kick_start(); }
            else if (hooks_.guest_ready()) {
                if (probe(target)) break;
                if (!app.empty() && hooks_.launch && now_ms() - last_launch_ms_.load() > 90000) { last_launch_ms_ = now_ms(); hooks_.launch(app); }
            }
            if (http && now_ms() - t0 > 2500) { reply(c, waking_page()); return; }
            if (now_ms() - t0 > 180000) return;                           // a non-HTTP client waits up to 3 minutes
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        SOCKET u = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (u == INVALID_SOCKET) return;
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(target)); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(u, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { closesocket(u); return; }
        std::thread back([this, u, c] { pipe(u, c); });
        pipe(c, u);
        shutdown(u, SD_BOTH); shutdown(c, SD_BOTH);
        back.join();
        closesocket(u);
    }

    // Looks at (without consuming) the request up to the end of its headers, waiting at most 1.5 s and 64 KiB.
    static std::string peek_head(SOCKET c) {
        std::vector<char> b(65536);
        DWORD to = 1500; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
        std::string head;
        for (const int64_t t0 = now_ms(); now_ms() - t0 < 1500;) {
            const int n = recv(c, b.data(), static_cast<int>(b.size()), MSG_PEEK);
            if (n <= 0) break;
            head.assign(b.data(), static_cast<size_t>(n));
            if (!looks_like_http(head.data(), n) || head.find("\r\n\r\n") != std::string::npos || n == static_cast<int>(b.size())) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        DWORD z = 0; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&z), sizeof z);
        return head;
    }

    // Answers a caller that isn't passed through. The request was only peeked at: closing with it unread makes Windows
    // reset the connection and the page can be lost, so read it out after sending and let the caller close first.
    static void reply(SOCKET c, const std::string& page) {
        send(c, page.data(), static_cast<int>(page.size()), 0);
        shutdown(c, SD_SEND);
        DWORD to = 1000; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
        char sink[4096];
        for (const int64_t t0 = now_ms(); now_ms() - t0 < 2000;) if (recv(c, sink, sizeof sink, 0) <= 0) break;
    }

    void pipe(SOCKET from, SOCKET to) {
        char buf[32768];
        for (;;) {
            const int n = recv(from, buf, sizeof buf, 0);
            if (n <= 0) break;
            last_data_ms_ = now_ms();
            for (int off = 0; off < n;) { const int w = send(to, buf + off, n - off, 0); if (w <= 0) return; off += w; }
        }
        shutdown(to, SD_SEND);
    }

    // Does anything answer behind the forward? (QEMU accepts the connection even when the Mac's port is closed, then drops it.)
    static bool probe(int target) {
        SOCKET u = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (u == INVALID_SOCKET) return false;
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(target)); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        bool ok = false;
        if (connect(u, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
            DWORD to = 3000; setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
            const char req[] = "HEAD / HTTP/1.0\r\n\r\n"; char b[16];
            ok = send(u, req, sizeof req - 1, 0) > 0 && recv(u, b, sizeof b, 0) > 0;
        }
        closesocket(u);
        return ok;
    }

    void kick_start() {
        bool exp = false;
        if (!starting_.compare_exchange_strong(exp, true)) return;
        std::thread([this] { hooks_.start(); starting_ = false; }).detach();
    }

    Hooks hooks_;
    std::mutex mu_;
    std::vector<SOCKET> socks_;
    std::vector<std::thread> threads_;
    std::atomic<bool> stopping_{false}, starting_{false};
    std::atomic<int> active_{0};
    std::atomic<int64_t> last_data_ms_{0}, last_launch_ms_{0};
};

} // namespace wsm::runtime
