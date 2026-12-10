#pragma once
// Full macOS session controller (docs/full-session.md). Owns the settings, the state machine and the job that
// swaps the console between the rootless account and the dedicated full-session account. Everything it needs from
// the daemon comes in through Hooks, so the sequencing is testable without a VM (wsm_full_session_tests).
#include "wsm/full_session.hpp"
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime::fullsession {

struct RegionInfo { std::string lang, locale, tz, kbd_id, kbd_name; };
RegionInfo windows_region();      // language / region / keyboard / IANA time zone of the Windows user (empty when unknown)

struct Hooks {
    enum class Vm { Ready, RestartRequired, Failed };
    // Start macOS if needed (desktop resource profile when asked) and wait until the rootless account is on the console.
    std::function<Vm(bool desktop_profile, bool restart_ok, std::string& err)> ensure_vm;
    // /bin/sh -s on the guest as the rootless user with passwordless sudo; the script is delivered on stdin.
    std::function<int(const std::string& script, std::string* out, uint32_t timeout_ms)> guest_script;
    std::function<int(const std::string& command, std::string* out, uint32_t timeout_ms)> guest_exec;
    std::function<bool(const std::string& text)> type_text;          // key events into the login window (QMP)
    std::function<bool(const std::string& qcode)> press;             // one key (tab, ret)
    std::function<void(bool on)> rootless_suspend;                   // stop / restore the window streamer, winshot, trim, idle rules
    std::function<bool(std::string& err)> open_desktop;              // the Mac screen full screen in a Windows window
    std::function<void()> close_desktop;
    std::function<bool()> vm_running;
    std::function<bool(std::string& pw)> rootless_password;          // the rootless account's saved password (login window on the way back)
    std::function<void(const std::string& line)> log;
    std::function<void(int ms)> sleep_ms;                            // injectable for tests
};

class FullSessionController {
public:
    FullSessionController(std::string wsm_root, Hooks hooks);
    ~FullSessionController();

    // Persisted settings (runtime\config\full-session.json).
    Settings settings() const;
    bool set_settings(const std::string& json, std::string& err);

    // Returns false with `err` (and `code`: "busy", "restart_required", "failed") when it cannot start.
    bool start(bool restart_ok, std::string& err, std::string& code);
    bool stop(std::string& err);
    // Re-open the desktop window of a running session (hotkey / tray / Start menu while already active).
    bool show(std::string& err);
    void recover();                                  // daemon start: re-adopt a session that was running
    bool suspended() const { return rootless_suspended(state()) || suspend_flag_.load(); }
    State state() const;
    std::string status_json() const;
    void join();

    // For tests.
    void run_start_sync(bool restart_ok);
    void run_stop_sync();

private:
    void set_state(State s, const std::string& note = {});
    void fail(const std::string& why);
    bool do_start(bool restart_ok);
    void do_stop();
    bool ensure_account(std::string& err);
    std::string console();
    bool wait_console(const std::string& want, int seconds);
    bool logout_user(const std::string& user, bool force);
    bool type_login(const std::string& user, const std::string& pw);
    void monitor_loop();
    bool stop_requested_on_mac();                    // the full-session account's menu (session_request_command)
    void save_state();
    void launch(std::function<void()> job);

    std::string root_;
    Hooks h_;
    mutable std::mutex mu_;
    Settings s_;
    State state_ = State::Off;
    std::string note_, error_, console_;
    std::atomic<bool> suspend_flag_{false}, stop_monitor_{false}, auto_failed_{false}, stop_pending_{false};
    std::thread job_, monitor_;
};
}
