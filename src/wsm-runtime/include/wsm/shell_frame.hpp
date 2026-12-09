#pragma once
// Windows 11 window chrome for WSM's own windows: dark/light title bar that follows the system, Mica / Acrylic
// backdrop, rounded corners. The decisions are pure and tested; apply_frame() calls DwmSetWindowAttribute.
// Streamed Mac windows are NOT touched: their pixels are opaque Mac content (docs/shell-integration.md).
#include <windows.h>
#include <dwmapi.h>
#include <cstdint>

namespace wsm::runtime::frame {

enum class Backdrop { None = 1, Mica = 2, Acrylic = 3, MicaAlt = 4 };     // DWM_SYSTEMBACKDROP_TYPE values
enum class Kind { MainWindow, Flyout, Opaque };                            // Manager window / transient popup with a glass client / popup whose client is fully painted (no backdrop shows)

constexpr DWORD kMinBuildForBackdrop = 22621;                              // DWMWA_SYSTEMBACKDROP_TYPE appeared in Windows 11 22H2

inline Backdrop backdrop_for(Kind kind, DWORD windows_build, bool transparency_enabled) {
    if (kind == Kind::Opaque || windows_build < kMinBuildForBackdrop || !transparency_enabled) return Backdrop::None;
    return kind == Kind::Flyout ? Backdrop::Acrylic : Backdrop::Mica;
}

struct TitleColors { BOOL dark; COLORREF caption; COLORREF text; };
constexpr COLORREF kColorDefault = 0xFFFFFFFF;                             // DWMWA_COLOR_DEFAULT: let Windows decide
// Dark: the Manager's own near-black caption (matches the page). Light: hand the colours back to Windows.
inline TitleColors title_colors(bool dark) {
    return dark ? TitleColors{TRUE, RGB(16, 18, 26), RGB(243, 245, 251)} : TitleColors{FALSE, kColorDefault, kColorDefault};
}

inline bool apps_use_dark() {
    DWORD v = 1, n = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}
inline bool transparency_on() {
    DWORD v = 1, n = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v != 0;
}
inline DWORD windows_build() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{}; vi.dwOSVersionInfoSize = sizeof(vi);
    if (auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) fn(&vi);
    return vi.dwBuildNumber;
}

// Applies theme-following title bar colours, rounded corners and the backdrop. Safe to call again when the system
// theme changes (WM_SETTINGCHANGE "ImmersiveColorSet"). Returns the backdrop that was requested.
inline Backdrop apply_frame(HWND hwnd, Kind kind, bool force_dark = false, bool force_dark_value = true) {
    const bool dark = force_dark ? force_dark_value : apps_use_dark();
    const auto tc = title_colors(dark);
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &tc.dark, sizeof(tc.dark));
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &tc.caption, sizeof(tc.caption));
    DwmSetWindowAttribute(hwnd, 36 /*DWMWA_TEXT_COLOR*/, &tc.text, sizeof(tc.text));
    const DWORD round = 2; /*DWMWCP_ROUND*/
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &round, sizeof(round));
    const Backdrop b = backdrop_for(kind, windows_build(), transparency_on());
    const DWORD bd = static_cast<DWORD>(b);
    DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &bd, sizeof(bd));
    return b;
}

} // namespace wsm::runtime::frame
