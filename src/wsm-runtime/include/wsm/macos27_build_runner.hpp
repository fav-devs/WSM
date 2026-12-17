#pragma once
// Settings > macOS 27 > Build: turns a working macOS 26 runtime into macOS 27 (macos27.hpp has
// the steps, src/wsm-guest/macos27/wsm27-build.sh does the work inside macOS). Hours long and
// restartable: the step reached is kept in runtime\config\macos27-build.json, and a WSM that
// starts with a build still marked running carries on from that step.
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {

class RuntimeHost;
class WindowStreamer;

class Macos27Builder {
public:
    Macos27Builder(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer);
    ~Macos27Builder();
    // Starts a build, or carries on from the step where the last one stopped or failed.
    bool start(std::string& err);
    // At WSM's start: carries on with a build that was running when WSM or Windows stopped.
    void resume_if_interrupted();
    bool busy() const { return busy_.load(); }
    // {"busy":..,"step":"..","index":n,"count":N,"label":"..","state":"..","error":"..","detail":".."}
    std::string status_json() const;

private:
    void run(int from);
    bool host_step(const std::string& id, std::string& err);
    bool guest_step(int index, std::string& err);
    bool check_wsmg(std::string& err);   // the payload's wsmg has `macos27`
    bool reboot(std::string& err);
    bool wait_ssh(int minutes, std::string* version);
    void save(const std::string& step, const std::string& state, const std::string& err);
    void set_detail(const std::string& d);
    std::string config(const std::string& name) const;

    std::string root_;
    RuntimeHost& runtime_;
    WindowStreamer& streamer_;
    std::atomic<bool> busy_{false};
    mutable std::mutex mu_;
    std::string step_, state_, error_, detail_;
    std::thread worker_;
};

} // namespace wsm::runtime
