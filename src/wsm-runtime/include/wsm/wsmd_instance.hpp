#pragma once
// wsmd_instance.hpp - one wsmd.exe per WSM root. wsmd takes the named mutex Local\WSM.wsmd.<hash of root> as the first
// thing it does (after the --wsm-vk-probe child check); whoever wants to start wsmd (WsmManager.exe, wsmlaunch.exe,
// the WinUI app) can ask wsmd_running() first, which is true from wsmd's first instruction, not only once it listens.
// Windows only.
#include <windows.h>

#include <string>

namespace wsm::runtime {

inline std::wstring wsmd_mutex_name(const std::string& root) {
    std::string key = root;
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/') c = '\\';
    }
    while (key.size() > 3 && key.back() == '\\') key.pop_back();
    unsigned long long h = 1469598103934665603ull;   // FNV-1a
    for (unsigned char c : key) { h ^= c; h *= 1099511628211ull; }
    return L"Local\\WSM.wsmd." + std::to_wstring(h);
}

// wsmd: takes the mutex. Returns the handle to keep for the life of the process, nullptr when another wsmd of this
// root already holds it, INVALID_HANDLE_VALUE when no mutex could be made (run anyway).
inline HANDLE claim_wsmd_instance(const std::string& root) {
    HANDLE m = CreateMutexW(nullptr, FALSE, wsmd_mutex_name(root).c_str());
    if (m && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(m); return nullptr; }
    return m ? m : INVALID_HANDLE_VALUE;
}

// Launchers: a wsmd of this root is alive (listening or still starting).
inline bool wsmd_running(const std::string& root) {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, wsmd_mutex_name(root).c_str());
    if (!m) return false;
    CloseHandle(m);
    return true;
}

} // namespace wsm::runtime
