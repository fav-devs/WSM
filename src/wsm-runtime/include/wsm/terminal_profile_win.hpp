// The "macOS" profile in Windows Terminal (docs/mac-shell.md): a JSON fragment in
// %LOCALAPPDATA%\Microsoft\Windows Terminal\Fragments\WSM\wsm.json, which both the stable and the Preview
// Terminal read. wsmd writes it at start unless the user removed it (`wsm terminal remove` leaves
// <root>\runtime\config\terminal-profile-off behind); `wsm terminal install|remove|status` manage it by hand.
// Windows only. The JSON itself is macshell::terminal_fragment (unit-tested).
#pragma once
#include <windows.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "wsm/mac_shell.hpp"

namespace wsm::runtime::terminal {

inline std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::filesystem::path fragment_path() {
    PWSTR p = nullptr;
    std::filesystem::path base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p) base = p;
    if (p) CoTaskMemFree(p);
    if (base.empty()) return {};
    return base / L"Microsoft" / L"Windows Terminal" / L"Fragments" / L"WSM" / L"wsm.json";
}
inline std::filesystem::path optout_path(const std::filesystem::path& root) { return root / L"runtime" / L"config" / L"terminal-profile-off"; }

// The fragment for this wsm.exe; the icon is wsm.ico next to it when there is one.
inline std::string fragment_for(const std::filesystem::path& wsm_exe) {
    std::error_code ec;
    const auto ico = wsm_exe.parent_path() / L"wsm.ico";
    return macshell::terminal_fragment(utf8(wsm_exe.wstring()), std::filesystem::exists(ico, ec) ? utf8(ico.wstring()) : std::string());
}

inline std::string read_all(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return f ? std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()) : std::string();
}

// "missing", "current", or "stale" (written for another wsm.exe, or an older layout).
inline std::string state(const std::filesystem::path& wsm_exe) {
    const auto f = fragment_path();
    std::error_code ec;
    if (f.empty() || !std::filesystem::exists(f, ec)) return "missing";
    return read_all(f) == fragment_for(wsm_exe) ? "current" : "stale";
}

inline bool install(const std::filesystem::path& wsm_exe, std::string& err) {
    const auto f = fragment_path();
    if (f.empty()) { err = "no LocalAppData folder"; return false; }
    const std::string want = fragment_for(wsm_exe);
    if (read_all(f) == want) return true;
    std::error_code ec;
    std::filesystem::create_directories(f.parent_path(), ec);
    auto tmp = f;
    tmp += L".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o || !(o << want) || !o.flush()) { err = "cannot write " + utf8(f.wstring()); return false; }
    }
    std::filesystem::rename(tmp, f, ec);
    if (ec) { std::filesystem::remove(tmp, ec); err = "cannot write " + utf8(f.wstring()); return false; }
    return true;
}

inline bool remove(std::string& err) {
    const auto f = fragment_path();
    if (f.empty()) return true;
    std::error_code ec;
    std::filesystem::remove(f, ec);
    if (ec) { err = ec.message(); return false; }
    std::filesystem::remove(f.parent_path(), ec);   // only when empty
    return true;
}

// wsmd at start: (re)writes the fragment for wsm.exe next to it, unless the user opted out.
inline void ensure_installed(const std::filesystem::path& root, const std::filesystem::path& wsm_exe) {
    std::error_code ec;
    if (std::filesystem::exists(optout_path(root), ec) || !std::filesystem::exists(wsm_exe, ec)) return;
    std::string err;
    install(wsm_exe, err);
}

}  // namespace wsm::runtime::terminal
