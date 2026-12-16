#pragma once
// wsmd's glue for the guest-multicall features, kept free of Win32 so it is unit tested
// (tests/wsm_guest_integration_tests.cpp):
//   - running Mac apps (A/M lines, docs/mac-apps-mirroring.md): macapps::Model, the tray section,
//     ACTIVATE/HIDE/QUIT/APPS_SYNC, /api/mac/*;
//   - WSM Companion (W/L lines, docs/companion.md): companion::Hub, /api/companion/*;
//   - connection changes: on (re)connect APPS_SYNC and a fresh W, on disconnect the Mac apps are
//     forgotten.
// Thread safe. Nothing here talks to the guest: lines to send are queued, and one sender thread in
// wsmd drains the queue with WindowStreamer::send_guest_command (ssh can take seconds; the watch loop
// that delivers guest events and the HTTP loop must never wait for it).
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "wsm/companion_model.hpp"
#include "wsm/mac_apps_model.hpp"
#include "wsm/progress_model.hpp"
#include "wsm/watchdog_model.hpp"

namespace wsm::runtime::guestint {

struct Outgoing { std::string line; size_t max_len = 4096; };
struct ApiResponse { int status = 200; std::string json; };

class Integration {
public:
    static constexpr size_t kMaxQueue = 64;

    // companion_enabled: false when runtime\config\companion-off exists (no W sent, every L refused).
    explicit Integration(bool companion_enabled = true) : companion_on_(companion_enabled) {}

    // ---- the shared Windows drives as the guest sees them
    void set_share(const std::string& guest_root, const std::vector<std::string>& drives, bool enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        hub_.share_root = guest_root;
        hub_.shared_drives = enabled ? drives : std::vector<std::string>{};
    }

    // ---- connection (call on every poll; acts on changes only)
    void on_connection(bool connected, int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        if (connected == connected_) return;
        connected_ = connected;
        if (!connected) {
            model_.clear();
            progress_.clear();
            queue_.clear();                    // nothing can be delivered; a reconnect resends what matters
            return;
        }
        (void)now_ms;
        hub_.reconnected();                    // the next snapshot goes out even if unchanged
        push_locked({macapps::sync_command(), 4096});
    }
    bool connected() const { std::lock_guard<std::mutex> lk(mu_); return connected_; }

    // ---- guest -> host lines (WindowStreamer::set_on_guest_event). For an allowed L request the
    // decision is returned; the caller performs it off this thread (ShellExecuteW & co).
    std::optional<companion::Decision> on_guest_event(char kind, const std::string& payload, int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        if (kind == 'A' || kind == 'M') {
            std::string err;
            if (!model_.on_line(kind, payload, now_ms, err)) ++bad_lines_;
            return std::nullopt;
        }
        if (kind == 'P') {
            if (auto r = macprogress::parse(payload)) progress_.on_report(std::move(*r), now_ms);
            else ++bad_lines_;
            return std::nullopt;
        }
        if (kind == 'G') {   // the watchdog's state (docs/guest-watchdog.md); kept across disconnects
            if (auto r = macwatch::parse(payload)) watchdog_.on_report(std::move(*r), now_ms);
            else ++bad_lines_;
            return std::nullopt;
        }
        if (kind == 'L') {
            if (!companion_on_) { ++refused_; return std::nullopt; }
            companion::Decision d = hub_.on_launch(payload, now_ms);
            if (!d.allowed) { ++refused_; return std::nullopt; }
            return d;
        }
        return std::nullopt;
    }

    // ---- the Mac's watchdog: the "watchdog" member of GET /api/vm/status (null before its first report)
    std::string watchdog_json(int64_t now_ms) const {
        std::lock_guard<std::mutex> lk(mu_);
        return watchdog_.json(now_ms);
    }

    // ---- host state the models need
    void set_host_windows(const std::vector<macapps::HostWindow>& w) {
        std::lock_guard<std::mutex> lk(mu_);
        model_.set_host_windows(w);
        host_windows_ = w;
    }
    // Taskbar overlays to change on the windows last passed to set_host_windows (Dock badges).
    std::vector<macapps::BadgeTracker::Change> badge_changes(int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        return badges_.changes(model_, host_windows_, now_ms);
    }
    // Taskbar progress bars to change on those windows (Mac downloads, docs/taskbar-progress.md).
    std::vector<macprogress::Tracker::Change> progress_changes(int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        return progress_.changes(host_windows_, now_ms);
    }
    // A fresh Windows snapshot (apps, windows, folders, status). Queues W when it changed (or after a
    // reconnect) and the guest is connected. Returns whether W was queued.
    bool set_snapshot(companion::Snapshot s) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!companion_on_) return false;
        std::string line = hub_.update(std::move(s));
        if (line.empty() || !connected_) {
            if (!line.empty()) hub_.reconnected();   // not delivered: send again once connected
            return false;
        }
        push_locked({line, companion::kMaxWLine});
        return true;
    }

    // ---- Mac app commands (tray, taskbar, API)
    bool mac_command(macapps::Verb verb, const std::string& bundle) {
        std::string line = macapps::command_line(verb, bundle);
        std::lock_guard<std::mutex> lk(mu_);
        if (line.empty() || !connected_) return false;
        push_locked({line, 4096});
        return true;
    }
    macapps::TraySection tray_section(int64_t now_ms) const {
        std::lock_guard<std::mutex> lk(mu_);
        return macapps::tray_section(model_, now_ms);
    }
    std::vector<macapps::TaskbarEntry> taskbar_entries(int64_t now_ms) const {
        std::lock_guard<std::mutex> lk(mu_);
        return macapps::taskbar_entries(model_, now_ms);
    }

    // ---- HTTP: /api/mac/* and /api/companion/*; nullopt for any other path.
    std::optional<ApiResponse> handle_api(const std::string& method, const std::string& path, const std::string& body,
                                          int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mu_);
        auto send = [this](size_t max_len) {
            return [this, max_len](const std::string& line) {
                if (!connected_ || line.empty()) return false;
                push_locked({line, max_len});
                return true;
            };
        };
        if (path.rfind("/api/mac/", 0) == 0) {
            if (auto r = macapps::handle_api(method, path, body, model_, now_ms, send(4096))) return ApiResponse{r->status, r->json};
            return ApiResponse{404, "{\"ok\":false,\"error\":\"not found\"}"};
        }
        if (path.rfind("/api/companion/", 0) == 0) {
            if (!companion_on_) return ApiResponse{503, "{\"ok\":false,\"error\":\"companion off\"}"};
            if (auto r = companion::handle_api(method, path, hub_, send(companion::kMaxWLine), now_ms)) return ApiResponse{r->status, r->json};
            return ApiResponse{404, "{\"ok\":false,\"error\":\"not found\"}"};
        }
        return std::nullopt;
    }

    // ---- the sender thread
    // Waits up to timeout_ms for queued lines and takes them all (oldest first).
    std::vector<Outgoing> take(int timeout_ms) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] { return !queue_.empty() || stopping_; });
        std::vector<Outgoing> out(queue_.begin(), queue_.end());
        queue_.clear();
        return out;
    }
    void stop() { { std::lock_guard<std::mutex> lk(mu_); stopping_ = true; } cv_.notify_all(); }
    bool stopping() const { std::lock_guard<std::mutex> lk(mu_); return stopping_; }

    // Diagnostics.
    std::string stats_json() const {
        std::lock_guard<std::mutex> lk(mu_);
        return "{\"connected\":" + std::string(connected_ ? "true" : "false") + ",\"companion\":" + (companion_on_ ? "true" : "false") +
               ",\"queued\":" + std::to_string(queue_.size()) + ",\"bad_lines\":" + std::to_string(bad_lines_) +
               ",\"refused_launches\":" + std::to_string(refused_) + ",\"dropped\":" + std::to_string(dropped_) + "}";
    }

private:
    // Snapshot lines replace an older queued one of the same kind; the queue is bounded.
    void push_locked(Outgoing o) {
        auto same_kind = [&](const Outgoing& q) {
            if (o.line.rfind("W ", 0) == 0) return q.line.rfind("W ", 0) == 0;
            return q.line == o.line;           // APPS_SYNC twice, the same ACTIVATE twice
        };
        for (auto it = queue_.begin(); it != queue_.end();) it = same_kind(*it) ? queue_.erase(it) : it + 1;
        if (queue_.size() >= kMaxQueue) { queue_.pop_front(); ++dropped_; }
        queue_.push_back(std::move(o));
        cv_.notify_one();
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Outgoing> queue_;
    std::vector<macapps::HostWindow> host_windows_;
    macapps::BadgeTracker badges_;
    macprogress::Tracker progress_;
    macwatch::Tracker watchdog_;
    macapps::Model model_;
    companion::Hub hub_;
    bool companion_on_ = true;
    bool connected_ = false;
    bool stopping_ = false;
    uint64_t bad_lines_ = 0, refused_ = 0, dropped_ = 0;
};

}  // namespace wsm::runtime::guestint
