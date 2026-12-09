#pragma once
// Pure helpers for files dropped on a streamed Mac window (docs/shell-integration.md, "Drag and drop"): where the file
// lives for the guest, and the command that asks the guest-side dropper to perform a real drop at a point.
#include <cctype>
#include <string>
#include <vector>
#include <windows.h>

namespace wsm::runtime::guestdrop {

inline std::string utf8_of(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// C:\Users\x\file.txt -> $HOME/Windows/C/Users/x/file.txt (as the WebDAV share mounts it).
// Empty for paths the share doesn't cover (\\server\share, \\?\ forms).
inline std::string guest_path_of_windows(const std::wstring& path) {
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return {};
    const wchar_t drive = static_cast<wchar_t>(towupper(path[0]));
    if (drive < L'A' || drive > L'Z') return {};
    std::wstring rest = path.substr(3);
    for (auto& c : rest) if (c == L'\\') c = L'/';
    while (!rest.empty() && rest.back() == L'/') rest.pop_back();
    return "$HOME/Windows/" + std::string(1, static_cast<char>(drive)) + (rest.empty() ? "" : "/" + utf8_of(rest));
}

// A double-quoted zsh word that keeps $HOME live and everything else literal.
inline std::string dq_home(const std::string& p) {
    std::string o = "\"";
    for (size_t i = 0; i < p.size(); ++i) {
        const char c = p[i];
        if (c == '$' && p.compare(i, 5, "$HOME") == 0) { o += "$HOME"; i += 4; continue; }
        if (c == '"' || c == '\\' || c == '$' || c == '`') o += '\\';
        o += c;
    }
    return o + "\"";
}

// File name safe to create in the guest staging folder: letters, digits and . - _ only.
inline std::string safe_name(const std::string& utf8) {
    std::string safe;
    for (char c : utf8) safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
    return safe;
}

// Runtime screen point of a pointer that is at (local_x, local_y) points inside a window whose origin is (win_x, win_y).
struct Point { int x = 0, y = 0; };
inline Point screen_point(int win_x, int win_y, int local_x, int local_y) { return {win_x + local_x, win_y + local_y}; }

// Exit status of the dropper wrapper when the guest has no dropper installed: the caller falls back to "open with".
constexpr int kNoDropper = 66;

// Shell command (run in the guest through the persistent ssh shell). The dropper is optional: without it the command exits with
// kNoDropper. `guest_paths` may use a leading $HOME (see guest_path_of_windows) and are quoted with dq_home.
inline std::string dropper_command(int x, int y, const std::vector<std::string>& guest_paths) {
    std::string cmd = "D=\"$HOME/Library/Caches/WSM/wsm_dropper\"; if [ -x \"$D\" ]; then /bin/launchctl asuser \"$(id -u)\" \"$D\" " + std::to_string(x) + " " + std::to_string(y);
    for (const auto& p : guest_paths) cmd += " " + dq_home(p);
    cmd += "; else (exit " + std::to_string(kNoDropper) + "); fi";   // a subshell: the persistent ssh shell must survive
    return cmd;
}

} // namespace wsm::runtime::guestdrop
