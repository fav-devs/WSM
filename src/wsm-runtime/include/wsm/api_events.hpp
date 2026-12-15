#pragma once
// GET /api/events (docs/architecture.md, "Talking to wsmd"): a Server-Sent Events stream that pushes wsmd's state
// instead of the Manager polling for it.
//   event: state   {"vm":{…GET /api/vm/status…},"setup":{…/api/provision/status…},"windows":[…/api/windows…],
//                   "loopback":[{"port","state","note"}…]}   (the Mac's loopback listeners tunnelled to this PC, docs/networking.md)
//                  whenever it changes (wsmd's worker looks every second, and at once after a change request)
//   event: ping    {"status_age_ms":N} every 2 s when nothing changed: "still alive, state as last sent"
// The stream's own thread never takes the API lock, so pings keep coming while a slow request holds it: a client
// that still gets pings knows wsmd is alive (busy at most); a status_age_ms that keeps growing means wsmd can't read
// the runtime's state. Pure and portable (tests/wsm_api_auth_tests.cpp).
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

namespace wsm::api_events {

// The latest state and a version that moves only when it changes. One worker publishes; any number of streams wait.
class Hub {
public:
    using clock = std::chrono::steady_clock;

    // Every refresh, changed or not (the age in pings counts from here). True when the state changed.
    bool publish(const std::string& state) {
        std::lock_guard<std::mutex> g(mu_);
        refreshed_ = clock::now();
        any_ = true;
        if (state == state_) return false;
        state_ = state;
        ++version_;
        cv_.notify_all();
        return true;
    }

    struct Next { uint64_t version = 0; std::string state; bool changed = false; };
    // Returns at once when the state is newer than `seen`, else when it changes or the timeout passes (changed false).
    Next wait(uint64_t seen, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait_for(l, timeout, [&] { return version_ != seen || closed_; });
        Next n;
        n.version = version_;
        n.changed = version_ != seen && version_ != 0;
        if (n.changed) n.state = state_;
        return n;
    }

    // Milliseconds since the last refresh (0 before the first: nothing is stale yet).
    int64_t age_ms() const {
        std::lock_guard<std::mutex> g(mu_);
        if (!any_) return 0;
        return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - refreshed_).count();
    }

    // At most `max` streams at once: each holds a thread and a connection.
    bool join(int max) {
        std::lock_guard<std::mutex> g(mu_);
        if (streams_ >= max) return false;
        ++streams_;
        return true;
    }
    void leave() { std::lock_guard<std::mutex> g(mu_); if (streams_ > 0) --streams_; }
    int streams() const { std::lock_guard<std::mutex> g(mu_); return streams_; }

    // Ends every wait at once (shutdown).
    void close() { std::lock_guard<std::mutex> g(mu_); closed_ = true; cv_.notify_all(); }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::string state_;
    uint64_t version_ = 0;
    clock::time_point refreshed_{};
    bool any_ = false, closed_ = false;
    int streams_ = 0;
};

// One SSE message. Data with line breaks goes out as one "data:" line per line, as the format wants.
inline std::string message(const std::string& event, const std::string& data, uint64_t id = 0) {
    std::string out;
    if (id) out += "id: " + std::to_string(id) + "\n";
    out += "event: " + event + "\n";
    size_t start = 0;
    for (;;) {
        const size_t nl = data.find('\n', start);
        std::string line = data.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out += "data: " + line + "\n";
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out + "\n";
}

// The response head. No Content-Length: the body is the stream; it ends when either side closes.
// "retry" asks EventSource-style clients to reconnect after 2 s.
inline std::string head() {
    return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\nCache-Control: no-cache\r\n"
           "Connection: close\r\nX-Accel-Buffering: no\r\n\r\nretry: 2000\n\n";
}

inline std::string ping(int64_t age_ms) { return message("ping", "{\"status_age_ms\":" + std::to_string(age_ms) + "}"); }

// The state event's payload from the three answers the Manager used to poll for.
inline std::string state_json(const std::string& vm, const std::string& setup, const std::string& windows, const std::string& loopback = "") {
    return "{\"vm\":" + (vm.empty() ? std::string("null") : vm) + ",\"setup\":" + (setup.empty() ? std::string("null") : setup) +
           ",\"windows\":" + (windows.empty() ? std::string("[]") : windows) +
           (loopback.empty() ? std::string() : ",\"loopback\":" + loopback) + "}";
}

}  // namespace wsm::api_events
