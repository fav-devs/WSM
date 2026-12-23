#pragma once
// Settings > macOS 27 > Build: turns a working macOS 26 runtime into macOS 27 (macos27.hpp has
// the steps, src/wsm-guest/macos27/wsm27-build.sh does the work inside macOS). Hours long and
// restartable: the step reached is kept in runtime\config\macos27-build.json, and a WSM that
// starts with a build still marked running carries on from that step.
#include <atomic>
#include <cstdint>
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
    // Settings > "Go back to macOS 26" / "Switch to macOS 27": both stay on the disk, WSM changes
    // which one starts and checks that it did; if it didn't come up, the one before starts again.
    bool start_switch(bool to26, std::string& err);
    // Copies the apps of macOS 26 that 27 doesn't have into 27 (wsm27-apps.sh).
    bool start_apps(std::string& err);
    // Once per runtime, by itself: apps from before the build would only fail to open.
    void bring_apps_if_due();
    // {"busy":..,"step":"..","index":n,"count":N,"label":"..","state":"..","error":"..","detail":".."}
    std::string status_json() const;

private:
    void run(int from);
    bool begin_job(const char* job, std::string& err);
    void end_job(const std::string& err);
    void run_switch(bool to26);
    void run_apps();
    bool stop_macos(std::string& err);
    void write_switch_state(bool is26, const std::string& version);
    bool macos26_on_disk() const;     // 27 runs and 26's volumes are still there
    bool has_macos26() const;         // 27's runtime still has 26, and the files that start it
    void offer_windows_ipsw();        // the restore image from Windows' Downloads, if it's there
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
    std::string job_;                 // "build", "apps", "to26" or "to27" while busy
    std::string job_error_;           // why the last switch didn't work
    std::atomic<int64_t> apps_not_before_{0};   // when bring_apps_if_due() may try again (now_s())
    std::thread worker_;
};

} // namespace wsm::runtime
