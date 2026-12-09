#include "wsm/tray_menu.hpp"
#include <iostream>
using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static const TrayItem* find(const std::vector<TrayItem>& m, TrayAction a) {
    for (auto& i : m) if (i.id == static_cast<int>(a)) return &i;
    return nullptr;
}
int main() {
    { TrayState s; s.vm = TrayVm::Running; s.open_apps = 2;
      auto m = build_tray_menu(s);
      CHECK(m[0].label == "macOS: Running (2 apps open)" && !m[0].enabled);
      CHECK(find(m, TrayAction::PauseRuntime) && !find(m, TrayAction::ResumeRuntime) && !find(m, TrayAction::StartRuntime));
      CHECK(find(m, TrayAction::StopRuntime)->enabled); }
    { TrayState s; s.vm = TrayVm::Paused; s.open_apps = 1;
      auto m = build_tray_menu(s);
      CHECK(m[0].label == "macOS: Paused (1 app open)");
      CHECK(find(m, TrayAction::ResumeRuntime) && !find(m, TrayAction::PauseRuntime)); }
    { TrayState s; s.vm = TrayVm::Stopped;
      auto m = build_tray_menu(s);
      CHECK(m[0].label == "macOS: Stopped");
      CHECK(find(m, TrayAction::StartRuntime)->enabled && !find(m, TrayAction::StopRuntime)->enabled); }
    { TrayState s; s.vm = TrayVm::Starting;
      auto m = build_tray_menu(s);
      CHECK(!find(m, TrayAction::StartRuntime)->enabled); }
    { TrayState s; s.vm = TrayVm::NotInstalled;
      auto m = build_tray_menu(s);
      CHECK(!find(m, TrayAction::StartRuntime)->enabled && !find(m, TrayAction::Desktop)->enabled);
      CHECK(find(m, TrayAction::Open)->enabled && find(m, TrayAction::Quit)->enabled); }
    { TrayState s; s.vm = TrayVm::Running; s.desktop_open = true; s.session_active = true;
      auto m = build_tray_menu(s);
      CHECK(find(m, TrayAction::Desktop)->checked);
      CHECK(find(m, TrayAction::FullSession)->label == "Stop full macOS session"); }
    // every actionable id is unique and non-zero
    { TrayState s; auto m = build_tray_menu(s); for (size_t i = 0; i < m.size(); ++i) for (size_t j = i + 1; j < m.size(); ++j)
        if (m[i].id && m[i].id == m[j].id) CHECK(false); }
    if (failures == 0) std::cout << "wsm_tray_menu_tests: all passed\n";
    return failures ? 1 : 0;
}
