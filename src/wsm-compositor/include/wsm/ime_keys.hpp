#pragma once
// ime_keys.hpp - WSM's windows have no Windows input method (#271): Pinyin and the others keep every key to compose
// text of their own. The keys go to macOS as they are and its own input method composes. Used by the app windows
// (compositor.cpp) and the Mac desktop window (desktop_window.cpp). Windows only.
#include <windows.h>
#include <imm.h>

#pragma comment(lib, "imm32.lib")

namespace wsm::compositor {

inline void disable_windows_ime(HWND hwnd) { ImmAssociateContext(hwnd, nullptr); }

// The key behind a VK_PROCESSKEY message (one an input method took anyway): its scan code says which. 0: none.
inline WPARAM process_key_vk(LPARAM lParam) {
    const UINT scan = ((lParam >> 16) & 0xff) | ((lParam & (1 << 24)) ? 0xe000u : 0u);
    const UINT vk = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
    if (vk == VK_LSHIFT || vk == VK_RSHIFT) return VK_SHIFT;
    if (vk == VK_LCONTROL || vk == VK_RCONTROL) return VK_CONTROL;
    if (vk == VK_LMENU || vk == VK_RMENU) return VK_MENU;
    return vk;
}

} // namespace wsm::compositor
