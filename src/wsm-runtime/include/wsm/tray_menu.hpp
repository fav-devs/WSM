#pragma once
// Pure description of the tray menu: what is shown for a given VM state. No Win32 here so it is unit tested.
#include <string>
#include <vector>

namespace wsm::runtime {

enum class TrayAction {
    None = 0, Open, StopRuntime, Quit, Desktop, FullSession,
    PauseRuntime, ResumeRuntime, StartRuntime, OpenFiles, Snapshots, ShowHideWindows, Launcher,
};

enum class TrayVm { Stopped, Starting, Running, Paused, Stopping, NotInstalled };

struct TrayState {
    TrayVm vm = TrayVm::Stopped;
    int open_apps = 0;
    bool desktop_open = false;
    bool session_active = false;   // full macOS session (docs/full-session.md) running
};

struct TrayItem {
    int id = 0;                    // a TrayAction value, 0 for a separator or the status line
    std::string label;
    bool enabled = true;
    bool checked = false;
    bool separator = false;
};

inline std::string tray_state_line(const TrayState& s) {
    switch (s.vm) {
    case TrayVm::NotInstalled: return "macOS is not set up yet";
    case TrayVm::Stopped:      return "macOS: Stopped";
    case TrayVm::Starting:     return "macOS: Starting...";
    case TrayVm::Stopping:     return "macOS: Shutting down...";
    case TrayVm::Paused:       return s.open_apps > 0 ? "macOS: Paused (" + std::to_string(s.open_apps) + (s.open_apps == 1 ? " app open)" : " apps open)") : "macOS: Paused";
    case TrayVm::Running:
        if (s.open_apps == 0) return "macOS: Running";
        return "macOS: Running (" + std::to_string(s.open_apps) + (s.open_apps == 1 ? " app open)" : " apps open)");
    }
    return "macOS";
}

inline std::vector<TrayItem> build_tray_menu(const TrayState& s) {
    using A = TrayAction;
    std::vector<TrayItem> m;
    auto item = [&](A a, std::string label, bool enabled = true, bool checked = false) {
        m.push_back({static_cast<int>(a), std::move(label), enabled, checked, false});
    };
    auto sep = [&] { m.push_back({0, "", false, false, true}); };
    const bool installed = s.vm != TrayVm::NotInstalled;
    const bool busy = s.vm == TrayVm::Starting || s.vm == TrayVm::Stopping;
    m.push_back({0, tray_state_line(s), false, false, false});
    sep();
    item(A::Open, "Open WSM");
    sep();
    if (s.vm == TrayVm::Running) item(A::PauseRuntime, "Pause macOS (free the CPU)", !busy);
    else if (s.vm == TrayVm::Paused) item(A::ResumeRuntime, "Resume macOS");
    else item(A::StartRuntime, "Start macOS", installed && !busy);
    item(A::StopRuntime, "Stop macOS", (s.vm == TrayVm::Running || s.vm == TrayVm::Paused));
    sep();
    item(A::Desktop, "Mac Desktop", installed, s.desktop_open);
    item(A::FullSession, s.session_active ? "Stop full macOS session" : "Start full macOS session", installed);
    sep();
    item(A::OpenFiles, "Open Mac files folder");
    item(A::Snapshots, "Snapshots...", installed);
    sep();
    item(A::Quit, "Quit WSM completely");
    return m;
}

} // namespace wsm::runtime
