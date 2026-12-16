#pragma once
// The "Mac apps" taskbar button (docs/mac-apps-mirroring.md): one button with its own AppUserModelID
// (WSM.MacApps) for the Mac apps that have no window on Windows (menu-bar apps, apps with every window
// closed). Clicking it pops up the tray's "Running on the Mac" menu; its jump list holds one entry per
// app, each running `wsmlaunch.exe --mac-app activate <bundle>`. Shown only while some Mac app is
// windowless; rules in macapps::taskbar_button_wanted / JumpListThrottle (tested).
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wsm/mac_apps_model.hpp"

namespace wsm::runtime {

class MacAppsTaskbar {
public:
    static constexpr const wchar_t* kAppId = L"WSM.MacApps";
    using SectionFn = std::function<macapps::TraySection()>;
    using ActionFn = std::function<void(const std::string& bundle, macapps::Verb verb)>;

    // bin_dir: where wsmlaunch.exe and wsm.ico are; wsm_root: for the cached app icons
    // (<root>\runtime\apps\icons\<bundle>.ico).
    MacAppsTaskbar(std::string wsm_root, std::string bin_dir, SectionFn section, ActionFn action);
    ~MacAppsTaskbar();
    MacAppsTaskbar(const MacAppsTaskbar&) = delete;
    MacAppsTaskbar& operator=(const MacAppsTaskbar&) = delete;

    void start();
    void stop();                                              // removes the button and the jump list
    void update(std::vector<macapps::TaskbarEntry> entries);  // any thread; applied within a second

private:
    void run();
    void tick(void* hwnd);
    void commit_jump_list(const std::vector<macapps::TaskbarEntry>& entries);
    void show_menu(void* hwnd);
    struct Proc;                                              // the window procedure (Win32 types stay in the .cpp)
    friend struct Proc;

    std::string root_, bin_;
    SectionFn section_;
    ActionFn action_;
    std::thread thread_;
    std::atomic<void*> hwnd_{nullptr};
    std::atomic<bool> stopping_{false};
    std::mutex mu_;
    std::vector<macapps::TaskbarEntry> pending_;
    bool have_pending_ = false;
    // Owned by the button's thread:
    macapps::JumpListThrottle throttle_;
    std::vector<macapps::TaskbarEntry> applied_;
    bool shown_ = false;
    bool dismissed_ = false;                                 // closed from the taskbar: hidden until wsmd restarts
};

}  // namespace wsm::runtime
