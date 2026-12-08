#pragma once
// WinshotClient: receives per-window frames from wsm_winshot (the guest LaunchAgent, see
// docs/per-window-capture.md). Opt-in (WSM_WINSHOT=1). Not used when the flag is off.
//
// An ssh -L tunnel (127.0.0.1:<free port> -> guest 127.0.0.1:4445) carries a TCP connection that
// speaks the wsm_winshot serve protocol: "SUB <wids> [ms]\n" in, 32-byte frame headers + BGRA out.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

class WinshotClient {
public:
    // ssh_tunnel_command(local_port) returns the full command line of the ssh process that
    // forwards 127.0.0.1:local_port to the helper's port inside the guest.
    // on_activity is called (from the receive thread) when a new frame or state arrives.
    WinshotClient(std::function<std::string(uint16_t)> ssh_tunnel_command, std::function<void()> on_activity,
                  std::function<void(const std::string&)> log);
    ~WinshotClient();

    void start();
    void stop();

    // Windows to stream (guest window ids). Cheap; only sends when the set changed.
    void set_windows(const std::vector<uint32_t>& wids);

    // Connected, and the helper reports Screen Recording permission granted.
    bool usable() const noexcept { return usable_.load(); }
    // This window has delivered at least one valid frame and has not since failed.
    bool serving(uint32_t wid) const;

    struct Frame { int w = 0, h = 0; uint32_t seq = 0; std::vector<uint8_t> bgra; };
    // Takes the newest frame of `wid` if it is newer than the last one taken (moves the pixels out).
    bool take(uint32_t wid, Frame& out);

    std::string status() const;   // one line for diagnostics

private:
    struct Slot { Frame frame; uint32_t taken_seq = 0; bool fresh = false; bool ok = false; };
    void run();
    bool open_tunnel(uint16_t& port);
    void close_tunnel();
    bool send_line(const std::string& line);
    void resend_subscription();

    std::function<std::string(uint16_t)> tunnel_cmd_;
    std::function<void()> on_activity_;
    std::function<void(const std::string&)> log_;
    std::atomic<bool> running_{false};
    std::atomic<bool> usable_{false};
    std::thread thread_;
    void* tunnel_proc_ = nullptr;      // HANDLE of the ssh process
    std::atomic<uintptr_t> sock_{~static_cast<uintptr_t>(0)};
    mutable std::mutex mu_;
    std::map<uint32_t, Slot> slots_;
    std::vector<uint32_t> wanted_;
    std::string last_sub_;
    std::mutex send_mu_;
    std::string hello_;
};

} // namespace wsm::runtime
