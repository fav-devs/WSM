#pragma once
// The Manager's top-level window, for wsmd's file and folder pickers (their owner) and "wsm snap-manager".
// The Manager is the WinUI 3 app <bin>\winui\WsmManagerWinUI.exe: its window has the WinUI desktop class and the
// title "WSM". Only a window of a process running that exe is returned, so another WinUI app titled "WSM" never
// becomes a picker's owner. Returns nullptr when the Manager isn't open.
#include <windows.h>
#include <filesystem>
#include <string>

namespace wsm::runtime {

inline HWND find_manager_window() {
    struct Search { std::wstring exe; HWND found = nullptr; } s;
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    s.exe = (std::filesystem::path(self).parent_path() / L"winui" / L"WsmManagerWinUI.exe").wstring();
    EnumWindows([](HWND hwnd, LPARAM param) -> BOOL {
        auto* s = reinterpret_cast<Search*>(param);
        wchar_t cls[64] = {};
        if (!IsWindowVisible(hwnd) || !GetClassNameW(hwnd, cls, 64) || wcscmp(cls, L"WinUIDesktopWin32WindowClass") != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) return TRUE;
        wchar_t image[MAX_PATH] = {};
        DWORD length = MAX_PATH;
        const bool ours = QueryFullProcessImageNameW(process, 0, image, &length) && _wcsicmp(image, s->exe.c_str()) == 0;
        CloseHandle(process);
        if (!ours) return TRUE;
        s->found = hwnd;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&s));
    return s.found;
}

}  // namespace wsm::runtime
