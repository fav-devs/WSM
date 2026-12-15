#pragma once
// Settings > Mac display (docs/window-mode-resize.md): the Mac screen size for window mode.
//   GET  /api/vm/guest-display   {setting:{mode,width,height}, resolved:{width,height,why}, current:{width,height},
//                                 restart_required, monitors:[{width,height,scale,primary}], modes:[...]}
//   POST /api/vm/guest-display   {mode:"auto"|"device"|"1080p"|"1440p"|"4k"|"hidpi"|"custom", width?, height?}
//                                -> the same, with ok:true. Applies at the next start of macOS (RuntimeHost::apply_profile:
//                                reims-graphics-pci's resolution is fixed while the VM runs).
// Also GET /api/settings/guest-display (an alias, for the Settings page's naming).
#include "wsm/guest_display.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace wsm::runtime::gd {

inline std::string config_path(const std::string& root) { return root + "/runtime/config/guest-display.json"; }

// The setting; with no file, a size set earlier with scripts/set-guest-display.ps1 (in vm.toml) stays as "custom".
inline Settings load(const std::string& root, const std::string& vm_extra_args) {
    Settings s;
    std::ifstream f(config_path(root), std::ios::binary);
    if (f) {
        std::stringstream ss; ss << f.rdbuf();
        if (from_json(ss.str(), Settings{}, s)) return s;
        return Settings{};
    }
    int w = 0, h = 0;
    current_from_args(vm_extra_args, w, h);
    if (w > 0 && h > 0) { s.mode = "custom"; s.width = w; s.height = h; }
    return s;
}

inline bool save(const std::string& root, const Settings& s) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(config_path(root)).parent_path(), ec);
    std::ofstream f(config_path(root), std::ios::binary | std::ios::trunc);
    f << to_json(s);
    return static_cast<bool>(f);
}

#ifdef _WIN32
// The Windows monitors: physical pixels (the display mode, whatever this process's DPI awareness) and scaling.
inline std::vector<Monitor> windows_monitors() {
    std::vector<Monitor> out;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static const auto get_dpi = [] {
        HMODULE m = LoadLibraryW(L"shcore.dll");
        return m ? reinterpret_cast<GetDpiForMonitorFn>(reinterpret_cast<void*>(GetProcAddress(m, "GetDpiForMonitor"))) : nullptr;
    }();
    struct Ctx { std::vector<Monitor>* out; GetDpiForMonitorFn dpi; } ctx{&out, get_dpi};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hm, &mi)) return TRUE;
        Monitor m;
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        const int lw = mi.rcMonitor.right - mi.rcMonitor.left, lh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) { m.width = static_cast<int>(dm.dmPelsWidth); m.height = static_cast<int>(dm.dmPelsHeight); if (dm.dmFields & DM_POSITION) { m.x = dm.dmPosition.x; m.y = dm.dmPosition.y; } }
        else { m.width = lw; m.height = lh; m.x = mi.rcMonitor.left; m.y = mi.rcMonitor.top; }
        float k = 1.0f;
        UINT dx = 0, dy = 0;
        if (c->dpi && c->dpi(hm, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy) == S_OK && dx > 0) k = dx / 96.0f;
        if (lw > 0 && m.width > lw + 8) k = std::max(k, static_cast<float>(m.width) / lw);   // a DPI-unaware view of it
        m.scale = k;
        m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        c->out->push_back(m);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return out;
}
#endif

// GET/POST handler. `vm_extra_args`: vm.toml as it is now (the current resolution is read from it).
inline bool handle_api(const std::string& method, const std::string& path, const std::string& body, const std::string& root,
                       const std::string& vm_toml, const std::vector<Monitor>& mons, int& code, std::string& json) {
    if (path != "/api/vm/guest-display" && path != "/api/settings/guest-display") return false;
    if (method != "GET" && method != "POST") { code = 405; json = "{\"ok\":false,\"error\":\"GET or POST\"}"; return true; }
    Settings cur = load(root, vm_toml);
    if (method == "POST") {
        Settings next;
        if (!from_json(body, cur, next)) {
            code = 400;
            json = "{\"ok\":false,\"error\":\"mode must be auto, device, 1080p, 1440p, 4k, hidpi or custom (custom: width and height)\"}";
            return true;
        }
        if (next.mode == "custom" && (next.width < kMinW || next.height < kMinH)) {
            code = 400; json = "{\"ok\":false,\"error\":\"custom needs width >= 1024 and height >= 640\"}"; return true;
        }
        if (!save(root, next)) { code = 500; json = "{\"ok\":false,\"error\":\"cannot write the setting\"}"; return true; }
        cur = next;
    }
    int w = 0, h = 0;
    current_from_args(vm_toml, w, h);
    const Choice c = resolve(cur, mons);
    const std::string st = status_json(cur, c, w, h, mons);
    code = 200;
    json = "{\"ok\":true,\"applies\":\"next macOS start\"," + st.substr(1);
    return true;
}

} // namespace wsm::runtime::gd
