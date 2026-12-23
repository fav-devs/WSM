#include "wsm/compositor.hpp"
#include "wsm/window_viewport.hpp"
#include "wsm/window_sync.hpp"
#include "wsm/window_resize.hpp"
#include "wsm/ime_keys.hpp"
#include "wsm/thumbnail.hpp"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>
#include <cstring>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")

namespace wsm::compositor {

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT WM_WSM_CREATE_OR_UPDATE = WM_APP + 1;
constexpr UINT WM_WSM_DESTROY          = WM_APP + 2;
constexpr UINT WM_WSM_QUIT             = WM_APP + 3;
constexpr UINT WM_WSM_RESCALE          = WM_APP + 4;   // UI scale changed: re-place every window
constexpr UINT WM_WSM_FULLSCREEN       = WM_APP + 5;   // wParam window id, lParam 1 = on (set_fullscreen)
constexpr UINT WM_WSM_ICONIC           = WM_APP + 7;   // wParam window id: tell DWM the thumbnail bitmaps are stale
constexpr UINT WM_WSM_BADGE            = WM_APP + 8;   // lParam BadgePayload*: the taskbar overlay (set_window_badge)
constexpr UINT WM_WSM_PROGRESS         = WM_APP + 9;   // wParam window id, lParam state << 16 | permille (set_window_progress)
constexpr UINT WM_DWMSENDICONICTHUMBNAIL_ = 0x0323;
constexpr UINT WM_DWMSENDICONICLIVEPREVIEWBITMAP_ = 0x0326;
constexpr UINT WM_WSM_PARK             = WM_APP + 6;   // lParam 1 = hide every app window (desktop mode)
constexpr UINT_PTR kSizeRecheckTimer   = 1;            // control window: windows waiting for the Mac's size (window_sync.hpp)
constexpr UINT kSizeRecheckMs          = 250;
constexpr UINT WM_WSM_RESTACK          = WM_APP + 10;  // lParam RestackPayload*, wParam 1 = activate (restack)

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

struct BadgePayload { uint64_t window_id; std::wstring text, description; };

// The overlay icon: a red disc with the badge text in white, drawn at the small-icon size for `dpi`.
// The disc and the text are rasterized here (anti-aliased by coverage) because GDI writes no alpha.
HICON make_badge_icon(const std::wstring& text, UINT dpi) {
    const int size = std::max(16, GetSystemMetricsForDpi(SM_CXSMICON, dpi));
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    void* text_bits = nullptr;
    void* color_bits = nullptr;
    HBITMAP text_bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &text_bits, nullptr, 0);
    HBITMAP color_bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &color_bits, nullptr, 0);
    HBITMAP mask_bmp = CreateBitmap(size, size, 1, 1, nullptr);
    HICON icon = nullptr;
    if (text_bmp && color_bmp && mask_bmp) {
        // 1. The text, white on black, grey-scale anti-aliased: its red channel is the text's coverage.
        HGDIOBJ old = SelectObject(dc, text_bmp);
        std::memset(text_bits, 0, static_cast<size_t>(size) * size * 4);
        const int chars = static_cast<int>(text.size());
        const int height = chars >= 3 ? size * 5 / 10 : chars == 2 ? size * 6 / 10 : size * 3 / 4;
        HFONT font = CreateFontW(-height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH, L"Segoe UI");
        HGDIOBJ old_font = SelectObject(dc, font);
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, TRANSPARENT);
        RECT r{0, 0, size, size};
        DrawTextW(dc, text.c_str(), chars, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();
        SelectObject(dc, old_font);
        DeleteObject(font);
        SelectObject(dc, old);
        // 2. Disc + text, premultiplied BGRA.
        const auto* tp = static_cast<const uint8_t*>(text_bits);
        auto* cp = static_cast<uint8_t*>(color_bits);
        const float c = (size - 1) / 2.0f, radius = size / 2.0f;
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const float d = std::sqrt((x - c) * (x - c) + (y - c) * (y - c));
                const float disc = std::clamp(radius - d, 0.0f, 1.0f);
                const size_t i = (static_cast<size_t>(y) * size + x) * 4;
                const float t = (tp[i + 2] / 255.0f) * disc;
                const float rr = 0xD1 * (1 - t) + 255 * t, gg = 0x34 * (1 - t) + 255 * t, bb = 0x38 * (1 - t) + 255 * t;
                cp[i + 0] = static_cast<uint8_t>(bb * disc);
                cp[i + 1] = static_cast<uint8_t>(gg * disc);
                cp[i + 2] = static_cast<uint8_t>(rr * disc);
                cp[i + 3] = static_cast<uint8_t>(255 * disc);
            }
        }
        ICONINFO ii{};
        ii.fIcon = TRUE;
        ii.hbmColor = color_bmp;
        ii.hbmMask = mask_bmp;   // all zero: the alpha channel decides
        icon = CreateIconIndirect(&ii);
    }
    if (text_bmp) DeleteObject(text_bmp);
    if (color_bmp) DeleteObject(color_bmp);
    if (mask_bmp) DeleteObject(mask_bmp);
    DeleteDC(dc);
    return icon;
}

uint32_t current_modifiers() {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000)   m |= 1u << 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= 1u << 1;
    if (GetKeyState(VK_MENU) & 0x8000)    m |= 1u << 2;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= 1u << 3;
    return m;
}

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr int64_t kWindowsWinsMs = 2500;   // after Windows sized a window the Mac gets this long to follow

// Maximized, or snapped/tiled by Windows (Win+arrows, Snap Layouts, dragging to a screen edge): the
// Windows size is the user's choice and stays; a Mac window that can't take it is shown 1:1 in the
// middle. IsWindowArranged (user32, newer Windows 10/11) is looked up at run time: older builds only
// have the maximized test.
bool windows_placed_it(HWND hwnd) {
    if (IsZoomed(hwnd)) return true;
    using ArrangedFn = BOOL(WINAPI*)(HWND);
    static const ArrangedFn arranged = [] {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        return u ? reinterpret_cast<ArrangedFn>(reinterpret_cast<void*>(GetProcAddress(u, "IsWindowArranged"))) : nullptr;
    }();
    return arranged && arranged(hwnd) != FALSE;
}

// Catmull-Rom bicubic (9 bilinear taps) for streamed Mac windows shown at a fractional scale (docs/shell-integration.md).
constexpr const char* kNativeShader = R"HLSL(
Texture2D tex : register(t0);
SamplerState smp : register(s0);
cbuffer cb : register(b0) { float2 tex_size; float2 pad; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 ps_main(VSOut i) : SV_Target {
    float2 sp = i.uv * tex_size;
    float2 t1 = floor(sp - 0.5) + 0.5;
    float2 f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t0 = (t1 - 1.0) / tex_size;
    float2 t3 = (t1 + 2.0) / tex_size;
    float2 t12 = (t1 + w2 / w12) / tex_size;
    float4 c = tex.SampleLevel(smp, float2(t0.x, t0.y), 0) * w0.x * w0.y
             + tex.SampleLevel(smp, float2(t12.x, t0.y), 0) * w12.x * w0.y
             + tex.SampleLevel(smp, float2(t3.x, t0.y), 0) * w3.x * w0.y
             + tex.SampleLevel(smp, float2(t0.x, t12.y), 0) * w0.x * w12.y
             + tex.SampleLevel(smp, float2(t12.x, t12.y), 0) * w12.x * w12.y
             + tex.SampleLevel(smp, float2(t3.x, t12.y), 0) * w3.x * w12.y
             + tex.SampleLevel(smp, float2(t0.x, t3.y), 0) * w0.x * w3.y
             + tex.SampleLevel(smp, float2(t12.x, t3.y), 0) * w12.x * w3.y
             + tex.SampleLevel(smp, float2(t3.x, t3.y), 0) * w3.x * w3.y;
    c.a = saturate(c.a);
    c.rgb = clamp(c.rgb, 0.0, c.a);          // premultiplied: no overshoot past alpha
    return c;
}
)HLSL";

struct WindowEntry {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    proto::WindowRect bounds{};
    bool visible = true;
    bool focused = false;
    bool in_move = false;        // the user is dragging/sizing it (Windows modal move loop)
    int sizing_edge = 0;         // WMSZ_* while the user drags an edge, else 0
    int64_t preview_until_ms = 0;  // after an edge drag: keep the resize preview until the Mac's frame catches up
    bool anchor_right = false;   // left-edge drag: content stays aligned to the right edge
    bool anchor_bottom = false;  // top-edge drag: content stays aligned to the bottom edge
    bool fullscreen = false;
    bool applying = false;       // SetWindowPos from the runtime's own geometry (not a Windows resize)
    bool suppress_escape_release = false;
    bool menu = false;
    bool app_window = false;     // created with WS_EX_APPWINDOW (its own taskbar button) when not owned
    uint64_t owner_id = 0;       // the window that owns it (a Mac sheet, dialog or panel of that window), 0 = none
    bool modal = false;          // it blocks its owner (a sheet, dialog or modal panel): a click there flashes it
    bool swallow_up = false;     // the press went to the modal window: its release goes nowhere either
    // Keeping the Mac and the Windows window the same size (window_sync.hpp).
    sync::SizeSync size_sync;
    sync::SizeLimits limits;       // what the Mac app accepts (learned from refusals)
    int64_t windows_size_ms = 0;   // Windows (snap, maximize, drag) last gave the window a size of its own
    bool letterbox = false;        // the Mac window can't fill the Windows window: drawn 1:1 in the middle
    int mac_w = 0, mac_h = 0;      // the Mac window's size at the last report, and since when (steady_ms)
    int64_t mac_size_ms = sync::MacReport::kNoReport;
    RECT restored_rect{};
    // Taskbar / Alt+Tab thumbnails: DWM can't capture a WS_EX_NOREDIRECTIONBITMAP window, so it asks us
    // (DwmSetIconicThumbnail / LivePreviewBitmap) and we answer from this copy of the last frame.
    // GPU resample at native device pixels (set_native_resample): the frame lives in src_tex and is drawn
    // by a bicubic pass into native_sc, which is exactly the on-screen size of the picture.
    ComPtr<ID3D11Texture2D> src_tex;
    ComPtr<ID3D11ShaderResourceView> src_srv;
    ComPtr<IDXGISwapChain1> native_sc;
    uint32_t native_w = 0, native_h = 0;
    bool native_shown = false;     // dcomp_visual currently shows native_sc
    bool drop_registered = false;  // RegisterDragDrop succeeded
    std::vector<uint8_t> shadow;
    uint32_t shadow_w = 0, shadow_h = 0;
    bool iconic_seen = false;      // DWM has asked for a bitmap at least once
    int64_t iconic_invalidated_ms = 0;
    LONG_PTR restored_style = 0;
    uint64_t frames_presented = 0;

    HWND hwnd = nullptr;
    ComPtr<IDXGISwapChain1> swap_chain;
    ComPtr<IDCompositionTarget> dcomp_target;
    ComPtr<IDCompositionVisual> dcomp_visual;
    std::wstring badge, badge_description;   // taskbar overlay (set_window_badge), "" = none
    int progress_state = 0, progress_permille = 0;   // taskbar progress (set_window_progress), 0 = none
    ComPtr<IDCompositionVisual> root_visual;
    ComPtr<IDCompositionVisual> background_visual;
    ComPtr<IDCompositionSurface> background_surface;
    uint32_t surface_w = 0;
    uint32_t surface_h = 0;
    uint32_t alloc_w = 0, alloc_h = 0;        // swap chain buffer size (>= surface size while resizing)
    bool native_stale = false;                // src_tex missed frames (skipped while resizing): next upload whole
    uint32_t background_rgba = 0xff000000;   // what background_surface holds
    uint32_t fill_rgba = 0xffececec;          // the frame's own background (bottom middle), for the fill preview
    lights::Lights lights;                    // set_window_lights
    bool lights_hover = false;                // the pointer is over one of the three (all show their glyph)
    lights::Light lights_pressed = lights::kNone;
    bool was_minimized = false;               // WM_SIZE saw SIZE_MINIMIZED: the next size is a restore
    ComPtr<IDCompositionVisual> lights_visual;
    ComPtr<IDCompositionSurface> lights_surface;
    int lights_sw = 0, lights_sh = 0;         // lights_surface size (device px)
    lights::Lights drawn_lights; lights::State drawn_state; int drawn_w = 0, drawn_h = 0; bool drawn_ok = false;
};

struct CreateUpdatePayload {
    proto::WindowDescriptor desc;
    std::string title;
};

struct RestackPayload {
    std::vector<uint64_t> ids;   // bottom first
};

} // namespace

uint32_t vk_to_mac_keycode(uint32_t vk) noexcept {
    switch (vk) {
        case 'A': return 0x00; case 'S': return 0x01; case 'D': return 0x02; case 'F': return 0x03;
        case 'H': return 0x04; case 'G': return 0x05; case 'Z': return 0x06; case 'X': return 0x07;
        case 'C': return 0x08; case 'V': return 0x09; case 'B': return 0x0B; case 'Q': return 0x0C;
        case 'W': return 0x0D; case 'E': return 0x0E; case 'R': return 0x0F; case 'Y': return 0x10;
        case 'T': return 0x11; case '1': return 0x12; case '2': return 0x13; case '3': return 0x14;
        case '4': return 0x15; case '6': return 0x16; case '5': return 0x17; case '9': return 0x19;
        case '7': return 0x1A; case '8': return 0x1C; case '0': return 0x1D; case 'O': return 0x1F;
        case 'U': return 0x20; case 'I': return 0x22; case 'P': return 0x23; case 'L': return 0x25;
        case 'J': return 0x26; case 'K': return 0x28; case 'N': return 0x2D; case 'M': return 0x2E;
        case VK_RETURN: return 0x24;
        case VK_TAB:    return 0x30;
        case VK_SPACE:  return 0x31;
        case VK_BACK:   return 0x33;
        case VK_ESCAPE: return 0x35;
        case VK_LWIN:   return 0x37; // Command
        case VK_SHIFT:
        case VK_LSHIFT: return 0x38;
        case VK_MENU:
        case VK_LMENU:  return 0x3A; // Option
        case VK_CONTROL:
        case VK_LCONTROL: return 0x3B;
        case VK_LEFT:   return 0x7B;
        case VK_RIGHT:  return 0x7C;
        case VK_DOWN:   return 0x7D;
        case VK_UP:     return 0x7E;
        case VK_DELETE: return 0x75;
        default:        return 0xFF;
    }
}

struct RootlessCompositor::Impl {
    InputCallbacks callbacks;
    bool dragging_out = false;     // DoDragDrop running (window thread only)
    // Text input (UI thread only). A VK_PACKET key-down is followed by exactly one WM_CHAR carrying its
    // UTF-16 unit; that WM_CHAR is text. WM_CHARs produced by ordinary keys are not: those keys are
    // already sent as key events.
    std::atomic<bool> native_resample{false};   // set_native_resample()
    ComPtr<ID3D11VertexShader> native_vs;
    ComPtr<ID3D11PixelShader> native_ps;
    ComPtr<ID3D11SamplerState> native_sampler;
    ComPtr<ID3D11Buffer> native_cb;
    bool native_ready = false, native_failed = false;
    std::atomic<bool> iconic_enabled{false};   // set_iconic_thumbnails()
    std::atomic<bool> parked{false};   // desktop mode: app windows stay hidden
    std::vector<HWND> hidden_by_hotkey;  // minimized by toggle_all_minimized (guarded by `mutex`)
    bool packet_pending = false;
    wchar_t high_surrogate = 0;
    void push_text_unit(uint64_t wid, wchar_t u) {
        wchar_t units[2];
        int n = 0;
        if (u >= 0xD800 && u <= 0xDBFF) { high_surrogate = u; return; }
        if (u >= 0xDC00 && u <= 0xDFFF) {
            if (!high_surrogate) return;
            units[0] = high_surrogate; units[1] = u; n = 2; high_surrogate = 0;
        } else { high_surrogate = 0; units[0] = u; n = 1; }
        char buf[16];
        const int len = WideCharToMultiByte(CP_UTF8, 0, units, n, buf, sizeof(buf), nullptr, nullptr);
        if (len > 0 && callbacks.on_text) callbacks.on_text(wid, std::string(buf, static_cast<size_t>(len)));
    }
    std::atomic<bool> running{false};
    std::thread pump_thread;
    DWORD pump_thread_id = 0;
    HWND control_hwnd = nullptr;
    bool recheck_armed = false;   // kSizeRecheckTimer is running (compositor thread only)
    UINT taskbar_created_msg = 0;            // "TaskbarButtonCreated": Explorer (re)made a button, overlays are gone
    ComPtr<ITaskbarList3> taskbar;           // created on the pump thread (an STA) when first needed

    ComPtr<ID3D11Device> d3d_device;
    ComPtr<ID3D11DeviceContext> d3d_context;
    ComPtr<IDXGIFactory2> dxgi_factory;
    ComPtr<IDCompositionDevice> dcomp_device;
    std::string adapter_name;

    mutable std::recursive_mutex mutex;
    std::atomic<float> ui_scale{1.0f};     // runtime points -> Windows pixels (requested)
    std::atomic<float> drawn_scale{1.0f};  // the scale the open windows are laid out with
    std::atomic<float> frame_density{1.0f}; // frame pixels per runtime point
    std::atomic<int> guest_screen_w{0}, guest_screen_h{0};   // the Mac's usable screen (points); 0 = unknown
    // While an edge is dragged the Windows window runs ahead of the Mac: 0 = the frame at its true size
    // (the rest empty), 1 = the last frame scaled to the window at once (GPU, no cost), 2 = true size on
    // the frame's own background colour. WSM_RESIZE_PREVIEW=none|stretch|fill, default stretch.
    std::atomic<int> resize_preview{1};
    std::unordered_map<uint64_t, std::unique_ptr<WindowEntry>> windows;
    std::unordered_map<HWND, uint64_t> hwnd_to_id;

    // Puts the window's badge on its taskbar button (pump thread). Called again on TaskbarButtonCreated.
    void apply_badge(WindowEntry& e) {
        if (!e.hwnd || e.menu || !ensure_taskbar()) return;
        HICON icon = e.badge.empty() ? nullptr : make_badge_icon(e.badge, std::max<UINT>(GetDpiForWindow(e.hwnd), 96));
        taskbar->SetOverlayIcon(e.hwnd, icon, e.badge.empty() ? nullptr : e.badge_description.c_str());
        if (icon) DestroyIcon(icon);   // the taskbar keeps its own copy
    }
    bool ensure_taskbar() {
        if (taskbar) return true;
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbar)))) return false;
        if (FAILED(taskbar->HrInit())) { taskbar.Reset(); return false; }
        return true;
    }
    // Puts the window's progress bar on its taskbar button (pump thread). Called again on TaskbarButtonCreated.
    void apply_progress(WindowEntry& e) {
        if (!e.hwnd || e.menu || !ensure_taskbar()) return;
        const TBPFLAG flag = e.progress_state == 1 ? TBPF_INDETERMINATE : e.progress_state == 2 ? TBPF_NORMAL : TBPF_NOPROGRESS;
        if (flag == TBPF_NORMAL) taskbar->SetProgressValue(e.hwnd, static_cast<ULONGLONG>(e.progress_permille), 1000);
        taskbar->SetProgressState(e.hwnd, flag);
    }

    // A 32-bit top-down DIB for DWM from the last frame, scaled to fit max_w x max_h (exactly that size
    // when `exact`, for the live preview which must match the client area). A neutral grey when the window has no frame yet.
    HBITMAP make_iconic_bitmap(uint64_t wid, int max_w, int max_h, bool exact) {
        if (max_w <= 0 || max_h <= 0) return nullptr;
        std::vector<uint8_t> px; int w = 0, h = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            auto it = windows.find(wid);
            if (it == windows.end()) return nullptr;
            auto& e = *it->second;
            e.iconic_seen = true;
            if (!e.shadow.empty()) {
                // DWM stretches the bitmap to its own box (the screen aspect), so the frame is fitted by ITS aspect and letterboxed below.
                const auto sz = exact ? ThumbSize{max_w, max_h} : fit_thumbnail(static_cast<int>(e.shadow_w), static_cast<int>(e.shadow_h), max_w, max_h, true);
                w = sz.w; h = sz.h;
                if (GetEnvironmentVariableW(L"WSM_ICONIC_DEBUG", nullptr, 0)) { char b[160]; wsprintfA(b, "iconic request max %dx%d exact=%d -> %dx%d (frame %ux%u)\n", max_w, max_h, exact ? 1 : 0, w, h, e.shadow_w, e.shadow_h); OutputDebugStringA(b); fputs(b, stderr); }
                px = resample_bgra(e.shadow.data(), static_cast<int>(e.shadow_w), static_cast<int>(e.shadow_h), static_cast<int>(e.shadow_w) * 4, w, h);
                if (!exact) { px = letterbox_bgra(px, w, h, max_w, max_h); w = max_w; h = max_h; }
            }
        }
        if (px.empty()) { w = std::min(max_w, 320); h = std::min(max_h, 200); px.assign(static_cast<size_t>(w) * h * 4, 0x30); for (size_t i = 3; i < px.size(); i += 4) px[i] = 255; }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) memcpy(bits, px.data(), px.size());
        return bmp;
    }

    bool init_d3d_and_dcomp(std::string& err) {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL achieved{};

        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, 2, D3D11_SDK_VERSION,
            &d3d_device, &achieved, &d3d_context
        );
        if (FAILED(hr)) {
            err = "D3D11CreateDevice failed";
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_device.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        ComPtr<IDXGIDevice> dxgi_device;
        hr = d3d_device.As(&dxgi_device);
        if (FAILED(hr)) {
            err = "QueryInterface(IDXGIDevice) failed";
            return false;
        }

        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                int len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
                if (len > 1) {
                    adapter_name.resize(static_cast<size_t>(len - 1));
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adapter_name.data(), len, nullptr, nullptr);
                }
            }
            adapter->GetParent(IID_PPV_ARGS(&dxgi_factory));
        }

        if (!dxgi_factory) {
            hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&dxgi_factory));
            if (FAILED(hr)) {
                err = "CreateDXGIFactory2 failed";
                return false;
            }
        }

        hr = DCompositionCreateDevice(dxgi_device.Get(), IID_PPV_ARGS(&dcomp_device));
        if (FAILED(hr)) {
            err = "DCompositionCreateDevice failed";
            return false;
        }
        return true;
    }

    // Caller holds the mutex. Windows gave the window a size of its own (Snap, Maximize, drag,
    // Win+arrows): true if the Mac window should be resized to it (runtime points in w, h).
    bool windows_sized(WindowEntry& e, int& w, int& h) {
        RECT c{}; GetClientRect(e.hwnd, &c);
        const float k = drawn_scale.load();
        const int64_t now = steady_ms();
        e.windows_size_ms = now;
        // The Mac may answer with a size it then keeps (or not answer at all): look again without a report.
        arm_size_recheck();
        const auto d = e.size_sync.windows_changed(static_cast<int>(std::lround(c.right / k)), static_cast<int>(std::lround(c.bottom / k)),
                                                    now, e.bounds.width, e.bounds.height);
        w = d.w; h = d.h;
        return d.act;
    }
    void send_resize(uint64_t wid, int w, int h) {
        if (!callbacks.on_window_action) return;
        proto::WindowActionEvent ev{};
        ev.window_id = wid;
        ev.action = static_cast<uint32_t>(proto::WindowActionKind::Resize);
        ev.arg1 = w; ev.arg2 = h;
        callbacks.on_window_action(ev);
    }

    // Where the frame is drawn in the client area. Fullscreen: fitted and centred. Otherwise at
    // its runtime size x UI scale, never stretched: while an edge is dragged the Windows window
    // runs ahead of the runtime's, and stretching showed squashed content (or, cut from a
    // stale rectangle, a strip of the macOS desktop). Left-edge drags align it to the right.
    bool resizing(const WindowEntry& e) const {
        return !e.fullscreen && !e.menu && (e.sizing_edge != 0 || (e.preview_until_ms && steady_ms() < e.preview_until_ms));
    }
    WindowViewport frame_view(const WindowEntry& entry, int client_w, int client_h) {
        const int sw = entry.surface_w ? static_cast<int>(entry.surface_w) : entry.bounds.width;
        const int sh = entry.surface_h ? static_cast<int>(entry.surface_h) : entry.bounds.height;
        if (entry.fullscreen || entry.bounds.width <= 0 || entry.bounds.height <= 0)
            return window_viewport(client_w, client_h, sw, sh, entry.fullscreen);
        const float k = drawn_scale.load();
        const float d = std::max(0.25f, frame_density.load());
        // The frame at its true size (pixels / density x UI scale), top-left aligned; parts of
        // the window outside the runtime's screen stay empty instead of stretching the rest.
        WindowViewport v{0, 0, entry.bounds.width * k, entry.bounds.height * k};
        const bool sizing = resizing(entry);
        if (entry.surface_w && entry.surface_h) {
            if (sizing) {
                // The newest frame is newer than the window list (~20 Hz) while sizing: its own size counts.
                v.width = entry.surface_w / d * k;
                v.height = entry.surface_h / d * k;
            } else {
                v.width = std::min(v.width, entry.surface_w / d * k);
                v.height = std::min(v.height, entry.surface_h / d * k);
            }
        }
        if (sizing && resize_preview.load() == 1 && !entry.letterbox && v.width > 0 && v.height > 0) {
            // Instant feedback: the last frame scaled to the window the user is dragging out, until the
            // Mac's frame of that size arrives (then the scale is ~1 again).
            return WindowViewport{0, 0, static_cast<float>(client_w), static_cast<float>(client_h)};
        }
        if (entry.anchor_right) v.x = client_w - v.width;
        if (entry.anchor_bottom) v.y = client_h - v.height;
        if (entry.letterbox) {
            // The Mac window could not take the Windows window's size (its minimum/maximum, a
            // snapped or maximized Windows window): 1:1 in the middle on black, not stuck in a corner.
            const auto p = sync::centered_placement(client_w, client_h, static_cast<int>(v.width), static_cast<int>(v.height));
            v = {p.x, p.y, p.w, p.h};
        }
        return v;
    }

    // OLE drop target on every app window: a file dropped from Explorer arrives with the pointer position (WM_DROPFILES had none).
    struct DropTarget : IDropTarget {
        Impl* impl; uint64_t wid; HWND hwnd; LONG refs = 1; bool files = false;
        DropTarget(Impl* i, uint64_t w, HWND h) : impl(i), wid(w), hwnd(h) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
            if (id == IID_IUnknown || id == IID_IDropTarget) { *out = static_cast<IDropTarget*>(this); AddRef(); return S_OK; }
            *out = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override { const LONG r = InterlockedDecrement(&refs); if (!r) delete this; return static_cast<ULONG>(r); }
        static bool has_files(IDataObject* d) {
            FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            // A drag WSM started from a Mac window coming back: not dropped into the Mac a second time.
            FORMATETC own{static_cast<CLIPFORMAT>(mac_drag_format()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            return d && d->QueryGetData(&f) == S_OK && d->QueryGetData(&own) != S_OK;
        }
        HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD, POINTL, DWORD* effect) override {
            files = has_files(d);
            if (GetEnvironmentVariableW(L"WSM_DROP_DEBUG", nullptr, 0)) { fputs("DragEnter", stderr); fputc(10, stderr); } *effect = files ? DROPEFFECT_COPY : DROPEFFECT_NONE; return S_OK;
        }
        HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override { *effect = files ? DROPEFFECT_COPY : DROPEFFECT_NONE; return S_OK; }
        HRESULT STDMETHODCALLTYPE DragLeave() override { files = false; return S_OK; }
        HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD, POINTL pt, DWORD* effect) override {
            *effect = DROPEFFECT_NONE;
            FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM m{};
            if (!d || FAILED(d->GetData(&f, &m))) return S_OK;
            std::vector<std::wstring> paths;
            if (HDROP drop = static_cast<HDROP>(GlobalLock(m.hGlobal))) {
                const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count && i < 64; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    std::wstring path(len, 0);
                    if (len && DragQueryFileW(drop, i, path.data(), len + 1)) paths.push_back(path);
                }
                GlobalUnlock(m.hGlobal);
            }
            ReleaseStgMedium(&m);
            files = false;
            if (paths.empty()) return S_OK;
            *effect = DROPEFFECT_COPY;
            POINT p{pt.x, pt.y}; ScreenToClient(hwnd, &p);
            int x = p.x, y = p.y;
            impl->map_point(wid, x, y);                      // window-local runtime points
            if (impl->callbacks.on_files_dropped_at) impl->callbacks.on_files_dropped_at(wid, x, y, paths);
            else if (impl->callbacks.on_files_dropped) impl->callbacks.on_files_dropped(wid, paths);
            return S_OK;
        }
    };
    // ---- dragging out of a Mac window (docs/drag-out.md)
    static UINT mac_drag_format() { static const UINT f = RegisterClipboardFormatW(L"WSM.MacDrag"); return f; }

    // CF_HDROP of fixed paths, "Preferred DropEffect" = copy, and WSM's own marker.
    struct OutDataObject : IDataObject {
        LONG refs = 1;
        std::vector<std::wstring> paths;
        explicit OutDataObject(std::vector<std::wstring> p) : paths(std::move(p)) {}
        static UINT effect_format() { static const UINT f = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT); return f; }
        bool ours(const FORMATETC* f) const {
            if (!f || !(f->tymed & TYMED_HGLOBAL) || f->dwAspect != DVASPECT_CONTENT) return false;
            return f->cfFormat == CF_HDROP || f->cfFormat == mac_drag_format() || f->cfFormat == effect_format();
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
            if (id == IID_IUnknown || id == IID_IDataObject) { *out = static_cast<IDataObject*>(this); AddRef(); return S_OK; }
            *out = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override { const LONG r = InterlockedDecrement(&refs); if (!r) delete this; return static_cast<ULONG>(r); }
        HRESULT STDMETHODCALLTYPE GetData(FORMATETC* f, STGMEDIUM* m) override {
            if (!m) return E_INVALIDARG;
            if (!ours(f)) return DV_E_FORMATETC;
            HGLOBAL h = nullptr;
            if (f->cfFormat == CF_HDROP) {
                size_t chars = 1;                                       // the closing empty string
                for (auto& p : paths) chars += p.size() + 1;
                h = GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof(wchar_t));
                if (!h) return E_OUTOFMEMORY;
                auto* df = static_cast<DROPFILES*>(GlobalLock(h));
                df->pFiles = sizeof(DROPFILES);
                df->fWide = TRUE;
                auto* w = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(DROPFILES));
                for (auto& p : paths) { std::memcpy(w, p.c_str(), (p.size() + 1) * sizeof(wchar_t)); w += p.size() + 1; }
                *w = 0;
                GlobalUnlock(h);
            } else {
                h = GlobalAlloc(GHND, sizeof(DWORD));
                if (!h) return E_OUTOFMEMORY;
                *static_cast<DWORD*>(GlobalLock(h)) = DROPEFFECT_COPY;
                GlobalUnlock(h);
            }
            m->tymed = TYMED_HGLOBAL;
            m->hGlobal = h;
            m->pUnkForRelease = nullptr;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* f) override { return ours(f) ? S_OK : DV_E_FORMATETC; }
        HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
            if (out) out->ptd = nullptr;
            return E_NOTIMPL;
        }
        HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
            if (!out) return E_INVALIDARG;
            *out = nullptr;
            if (dir != DATADIR_GET) return E_NOTIMPL;
            FORMATETC f[3] = {{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                              {static_cast<CLIPFORMAT>(effect_format()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                              {static_cast<CLIPFORMAT>(mac_drag_format()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
            return SHCreateStdEnumFmtEtc(3, f, out);
        }
        HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
        HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
        HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
    };

    // Ends the drag on release; before the drop goes ahead, waits for the files (wait_ready).
    struct OutDropSource : IDropSource {
        LONG refs = 1;
        std::function<bool()> wait_ready;
        explicit OutDropSource(std::function<bool()> w) : wait_ready(std::move(w)) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
            if (id == IID_IUnknown || id == IID_IDropSource) { *out = static_cast<IDropSource*>(this); AddRef(); return S_OK; }
            *out = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override { const LONG r = InterlockedDecrement(&refs); if (!r) delete this; return static_cast<ULONG>(r); }
        HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
            if (escape) return DRAGDROP_S_CANCEL;
            if (keys & MK_LBUTTON) return S_OK;
            bool ok = true;
            if (wait_ready) {
                HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
                ok = wait_ready();
                SetCursor(old);
            }
            return ok ? DRAGDROP_S_DROP : DRAGDROP_S_CANCEL;
        }
        HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
    };

    // The pointer (client coordinates of hwnd) is outside every app window.
    bool outside_app_windows(HWND hwnd, LPARAM lParam) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (PtInRect(&rc, pt)) return false;
        ClientToScreen(hwnd, &pt);
        HWND under = WindowFromPoint(pt);
        HWND top = under ? GetAncestor(under, GA_ROOT) : nullptr;
        std::lock_guard<std::recursive_mutex> lock(mutex);
        return !top || hwnd_to_id.count(top) == 0;
    }

    void run_drag_out(OutgoingDrag d) {
        ReleaseCapture();
        dragging_out = true;
        auto* obj = new OutDataObject(d.paths);
        auto* src = new OutDropSource(d.wait_ready);
        DWORD effect = DROPEFFECT_NONE;
        const HRESULT hr = DoDragDrop(obj, src, DROPEFFECT_COPY, &effect);
        obj->Release();
        src->Release();
        dragging_out = false;
        if (d.done) d.done(hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE);
    }

    void register_drop_target(WindowEntry& e, uint64_t wid) {
        auto* t = new DropTarget(this, wid, e.hwnd);
        const HRESULT rhr = RegisterDragDrop(e.hwnd, t);
        if (GetEnvironmentVariableW(L"WSM_DROP_DEBUG", nullptr, 0)) { char b[100]; wsprintfA(b, "RegisterDragDrop hr=%08x", static_cast<unsigned>(rhr)); OutputDebugStringA(b); fputs(b, stderr); fputc(10, stderr); }
        if (SUCCEEDED(rhr)) e.drop_registered = true;
        else DragAcceptFiles(e.hwnd, TRUE);                // OLE not available on this thread: the old WM_DROPFILES path
        t->Release();
    }

    bool init_native() {
        if (native_ready) return true;
        if (native_failed) return false;
        native_failed = true;
        ComPtr<ID3DBlob> vsb, psb, err;
        if (FAILED(D3DCompile(kNativeShader, strlen(kNativeShader), nullptr, nullptr, nullptr, "vs_main", "vs_4_0", 0, 0, &vsb, &err))) return false;
        if (FAILED(D3DCompile(kNativeShader, strlen(kNativeShader), nullptr, nullptr, nullptr, "ps_main", "ps_4_0", 0, 0, &psb, &err))) return false;
        if (FAILED(d3d_device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &native_vs))) return false;
        if (FAILED(d3d_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &native_ps))) return false;
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(d3d_device->CreateSamplerState(&sd, &native_sampler))) return false;
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(d3d_device->CreateBuffer(&bd, nullptr, &native_cb))) return false;
        native_ready = true; native_failed = false;
        return true;
    }
    // Native resample applies when it is on and the picture is shown at a scale other than 1:1.
    bool wants_native(const WindowEntry& e, const WindowViewport& v) {
        if (!native_resample.load() || e.menu || !e.surface_w || !e.surface_h || v.width < 1 || v.height < 1) return false;
        if (resizing(e)) return false;   // a swap chain per size step is the slow part: DComp scales until it settles
        return std::fabs(v.width / e.surface_w - 1.0f) > 0.004f || std::fabs(v.height / e.surface_h - 1.0f) > 0.004f;
    }
    // Draws src_tex into native_sc (size = the picture's on-screen size). Caller holds the mutex.
    bool render_native(WindowEntry& e) {
        if (!e.src_srv || !e.native_sc || !native_ready) return false;
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(e.native_sc->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(d3d_device->CreateRenderTargetView(back.Get(), nullptr, &rtv))) return false;
        const float size[4] = {static_cast<float>(e.surface_w), static_cast<float>(e.surface_h), 0, 0};
        d3d_context->UpdateSubresource(native_cb.Get(), 0, nullptr, size, 0, 0);
        const float clear[4] = {0, 0, 0, 0};
        d3d_context->ClearRenderTargetView(rtv.Get(), clear);
        ID3D11RenderTargetView* rtvs[] = {rtv.Get()};
        d3d_context->OMSetRenderTargets(1, rtvs, nullptr);
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(e.native_w), static_cast<float>(e.native_h), 0, 1};
        d3d_context->RSSetViewports(1, &vp);
        d3d_context->IASetInputLayout(nullptr);
        d3d_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3d_context->VSSetShader(native_vs.Get(), nullptr, 0);
        d3d_context->PSSetShader(native_ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[] = {e.src_srv.Get()};
        d3d_context->PSSetShaderResources(0, 1, srvs);
        ID3D11SamplerState* smps[] = {native_sampler.Get()};
        d3d_context->PSSetSamplers(0, 1, smps);
        ID3D11Buffer* cbs[] = {native_cb.Get()};
        d3d_context->PSSetConstantBuffers(0, 1, cbs);
        d3d_context->Draw(3, 0);
        ID3D11ShaderResourceView* none[] = {nullptr};
        d3d_context->PSSetShaderResources(0, 1, none);
        d3d_context->OMSetRenderTargets(0, nullptr, nullptr);
        const HRESULT phr = e.native_sc->Present(0, 0);
        if (GetEnvironmentVariableW(L"WSM_NATIVE_DEBUG", nullptr, 0)) { char b[200]; wsprintfA(b, "native render %ux%u from %ux%u hr=%08x", e.native_w, e.native_h, e.surface_w, e.surface_h, static_cast<unsigned>(phr)); OutputDebugStringA(b); fputs(b, stderr); fputc(10, stderr); }
        return SUCCEEDED(phr);
    }
    // Makes sure native_sc exists at (w, h). Caller holds the mutex.
    bool ensure_native_chain(WindowEntry& e, uint32_t w, uint32_t h) {
        if (e.native_sc && e.native_w == w && e.native_h == h) return true;
        if (e.native_sc) {
            if (SUCCEEDED(e.native_sc->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) { e.native_w = w; e.native_h = h; return true; }
            e.native_sc.Reset();
        }
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w; scd.Height = h; scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(dxgi_factory->CreateSwapChainForComposition(d3d_device.Get(), &scd, nullptr, &e.native_sc))) return false;
        e.native_w = w; e.native_h = h;
        return true;
    }
    // The frame as a shader resource, at the frame's size. Updates the whole texture from `px`.
    bool upload_native_source(WindowEntry& e, uint32_t w, uint32_t h, uint32_t stride, const uint8_t* px,
                              uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool partial) {
        if (!e.src_tex || e.surface_w != w || e.surface_h != h || !e.src_srv) { /* handled by caller via recreate */ }
        D3D11_TEXTURE2D_DESC td{};
        bool recreate = !e.src_tex;
        if (e.src_tex) { e.src_tex->GetDesc(&td); recreate = td.Width != w || td.Height != h; }
        if (recreate) {
            e.src_tex.Reset(); e.src_srv.Reset();
            td = {}; td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d_device->CreateTexture2D(&td, nullptr, &e.src_tex))) return false;
            if (FAILED(d3d_device->CreateShaderResourceView(e.src_tex.Get(), nullptr, &e.src_srv))) return false;
            partial = false;
        }
        if (partial) {
            D3D11_BOX box{dx, dy, 0, dx + dw, dy + dh, 1};
            d3d_context->UpdateSubresource(e.src_tex.Get(), 0, &box, px + static_cast<size_t>(dy) * stride + static_cast<size_t>(dx) * 4u, stride, 0);
        } else {
            d3d_context->UpdateSubresource(e.src_tex.Get(), 0, nullptr, px, stride, 0);
        }
        return true;
    }

    // The 1x1 background's colour (premultiplied BGRA), redrawn only when it changes.
    void set_background(WindowEntry& e, uint32_t bgra) {
        if (!e.background_surface || e.background_rgba == bgra) return;
        ComPtr<ID3D11Texture2D> texture; POINT offset{};
        if (FAILED(e.background_surface->BeginDraw(nullptr, IID_PPV_ARGS(&texture), &offset))) return;
        D3D11_BOX box{static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
            static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1};
        d3d_context->UpdateSubresource(texture.Get(), 0, &box, &bgra, 4, 0);
        e.background_surface->EndDraw();
        e.background_rgba = bgra;
    }

    // The traffic lights' visual: a small premultiplied surface at the discs' bounding box, redrawn only when the lights,
    // the hover/pressed state or the size on screen change. Caller holds the mutex and commits.
    void update_lights(WindowEntry& e) {
        if (!dcomp_device || !d3d_context || !e.root_visual) return;
        auto hide = [&] { if (e.lights_visual) e.lights_visual->SetContent(nullptr); e.drawn_ok = false; };
        if (!lights::complete(e.lights) || e.menu || !e.surface_w || !e.surface_h) { hide(); return; }
        RECT client{}; GetClientRect(e.hwnd, &client);
        const auto view = frame_view(e, client.right, client.bottom);
        const float k = drawn_scale.load();
        const double src_w = e.fullscreen ? static_cast<double>(e.bounds.width) : std::max(1.0, std::round(static_cast<double>(view.width) / k));
        const double sc = static_cast<double>(view.width) / std::max(1.0, src_w);   // device pixels per runtime point
        if (sc <= 0) { hide(); return; }
        const lights::Rect box = lights::bounds(e.lights);
        const int w = static_cast<int>(std::ceil(box.w * sc)) + 1, h = static_cast<int>(std::ceil(box.h * sc)) + 1;
        if (w <= 0 || h <= 0 || w > 1024 || h > 1024) { hide(); return; }
        if (!e.lights_surface || e.lights_sw != w || e.lights_sh != h) {
            e.lights_surface.Reset();
            if (FAILED(dcomp_device->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &e.lights_surface))) { hide(); return; }
            e.lights_sw = w; e.lights_sh = h; e.drawn_ok = false;
        }
        if (!e.lights_visual) {
            if (FAILED(dcomp_device->CreateVisual(&e.lights_visual))) return;
            e.root_visual->AddVisual(e.lights_visual.Get(), TRUE, nullptr);   // on top of the frame
        }
        lights::State st; st.group_hover = e.lights_hover; st.pressed = e.lights_pressed;
        if (!e.drawn_ok || !(e.drawn_lights == e.lights) || e.drawn_state.group_hover != st.group_hover ||
            e.drawn_state.pressed != st.pressed || e.drawn_w != w || e.drawn_h != h) {
            std::vector<uint32_t> px;
            lights::render(px, w, h, box, sc, e.lights, st);
            ComPtr<ID3D11Texture2D> texture; POINT offset{};
            if (SUCCEEDED(e.lights_surface->BeginDraw(nullptr, IID_PPV_ARGS(&texture), &offset))) {
                D3D11_BOX b{static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0, static_cast<UINT>(offset.x + w), static_cast<UINT>(offset.y + h), 1};
                d3d_context->UpdateSubresource(texture.Get(), 0, &b, px.data(), static_cast<UINT>(w) * 4u, 0);
                e.lights_surface->EndDraw();
                e.drawn_lights = e.lights; e.drawn_state = st; e.drawn_w = w; e.drawn_h = h; e.drawn_ok = true;
            }
        }
        e.lights_visual->SetContent(e.lights_surface.Get());
        e.lights_visual->SetOffsetX(static_cast<float>(std::lround(view.x + box.x * sc)));
        e.lights_visual->SetOffsetY(static_cast<float>(std::lround(view.y + box.y * sc)));
    }

    // Hover / pressed changed (window thread): redraw the lights.
    void lights_state(uint64_t wid, bool hover, lights::Light pressed) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid);
        if (it == windows.end()) return;
        auto& e = *it->second;
        if (e.lights_hover == hover && e.lights_pressed == pressed) return;
        e.lights_hover = hover; e.lights_pressed = pressed;
        update_lights(e);
        dcomp_device->Commit();
    }

    void layout(WindowEntry& entry) {
        if (!entry.dcomp_visual || !entry.surface_w || !entry.surface_h) return;
        RECT client{}; GetClientRect(entry.hwnd, &client);
        const auto view = frame_view(entry, client.right, client.bottom);
        if (wants_native(entry, view) && init_native() && entry.src_srv) {
            // Native device pixels: a swap chain exactly as big as the picture on screen, drawn by the bicubic pass.
            const uint32_t nw = static_cast<uint32_t>(std::lround(view.width)), nh = static_cast<uint32_t>(std::lround(view.height));
            if (nw > 0 && nh > 0 && ensure_native_chain(entry, nw, nh)) {
                entry.dcomp_visual->SetContent(entry.native_sc.Get());
                entry.dcomp_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                D2D_MATRIX_3X2_F identity{1, 0, 0, 1, std::round(view.x), std::round(view.y)};
                entry.dcomp_visual->SetTransform(identity);
                entry.native_shown = true;
                render_native(entry);
                goto background;
            }
        }
        if (entry.native_shown) {                       // back to the frame-sized swap chain scaled by DComp
            entry.dcomp_visual->SetContent(entry.swap_chain.Get());
            entry.dcomp_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
            entry.native_shown = false;
        }
        {
            D2D_MATRIX_3X2_F transform{view.width / entry.surface_w, 0, 0, view.height / entry.surface_h, view.x, view.y};
            entry.dcomp_visual->SetTransform(transform);
        }
        background:
        const bool fill = resizing(entry) && resize_preview.load() == 2;
        if ((entry.fullscreen || entry.letterbox || fill) && !entry.background_visual) {
            if (SUCCEEDED(dcomp_device->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
                    DXGI_ALPHA_MODE_PREMULTIPLIED, &entry.background_surface))) {
                ComPtr<ID3D11Texture2D> texture; POINT offset{};
                if (SUCCEEDED(entry.background_surface->BeginDraw(nullptr, IID_PPV_ARGS(&texture), &offset))) {
                    const uint32_t black = 0xff000000;
                    D3D11_BOX box{static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
                        static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1};
                    d3d_context->UpdateSubresource(texture.Get(), 0, &box, &black, 4, 0);
                    entry.background_surface->EndDraw();
                    if (SUCCEEDED(dcomp_device->CreateVisual(&entry.background_visual))) {
                        entry.background_visual->SetContent(entry.background_surface.Get());
                        entry.root_visual->AddVisual(entry.background_visual.Get(), FALSE, entry.dcomp_visual.Get());
                    }
                }
            }
        }
        if (entry.background_visual) {
            D2D_MATRIX_3X2_F background{static_cast<float>(client.right), 0, 0, static_cast<float>(client.bottom), 0, 0};
            entry.background_visual->SetTransform(background);
            if (fill && !entry.fullscreen && !entry.letterbox) set_background(entry, entry.fill_rgba);
            else set_background(entry, 0xff000000);
            entry.background_visual->SetContent((entry.fullscreen || entry.letterbox || fill) ? entry.background_surface.Get() : nullptr);
        }
        update_lights(entry);
        dcomp_device->Commit();
    }

    template<typename T> bool map_point(uint64_t wid, T& x, T& y) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid); if (it == windows.end()) return false;
        auto& entry = *it->second;
        RECT client{}; GetClientRect(entry.hwnd, &client);
        const auto view = frame_view(entry, client.right, client.bottom);
        int mx = static_cast<int>(x), my = static_cast<int>(y);
        // Window-local runtime points: the view covers the drawn part of the window.
        int src_w = entry.bounds.width, src_h = entry.bounds.height;
        if (!entry.fullscreen) {
            const float k = drawn_scale.load();
            src_w = std::max(1, static_cast<int>(std::lround(view.width / k)));
            src_h = std::max(1, static_cast<int>(std::lround(view.height / k)));
        }
        const bool inside = viewport_point(view, src_w, src_h, mx, my);
        x = static_cast<T>(mx); y = static_cast<T>(my);
        return inside;
    }

    RECT display_rect(const WindowEntry& entry) {
        const float k = drawn_scale.load();
        RECT result{std::lround(entry.bounds.x * k), std::lround(entry.bounds.y * k), 0, 0};
        result.right = result.left + std::lround(entry.bounds.width * k);
        result.bottom = result.top + std::lround(entry.bounds.height * k);
        if (!entry.menu) return result;
        for (const auto& [id, parent] : windows) {
            if (!parent->fullscreen || parent->pid != entry.pid) continue;
            RECT client{}, screen{}; GetClientRect(parent->hwnd, &client); GetWindowRect(parent->hwnd, &screen);
            const auto view = window_viewport(client.right, client.bottom, parent->bounds.width, parent->bounds.height, true);
            const float scale = view.width / parent->bounds.width;
            result.left = screen.left + static_cast<LONG>(view.x + (entry.bounds.x - parent->bounds.x) * scale);
            result.top = screen.top + static_cast<LONG>(view.y + (entry.bounds.y - parent->bounds.y) * scale);
            result.right = result.left + static_cast<LONG>(entry.bounds.width * scale);
            result.bottom = result.top + static_cast<LONG>(entry.bounds.height * scale);
            break;
        }
        return result;
    }

    // The runtime makes the Mac window fill its screen while the Windows window is fullscreen
    // and puts it back afterwards (#150): only then is the picture sharp and the right shape.
    // Told outside the lock: the runtime answers by moving windows, which takes it again.
    // restack: on this thread, as SetWindowPos sends the windows messages that take the lock.
    void handle_restack(const std::vector<uint64_t>& ids, bool activate) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto app_window = [](const WindowEntry& e) {
            return e.hwnd && !e.menu && !e.fullscreen && IsWindowVisible(e.hwnd) && !IsIconic(e.hwnd);
        };
        std::vector<HWND> ours;
        for (auto& [id, e] : windows) if (app_window(*e)) ours.push_back(e->hwnd);
        auto is_ours = [&](HWND h) { return std::find(ours.begin(), ours.end(), h) != ours.end(); };
        auto top_of_ours = [&]() -> HWND {
            for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) if (is_ours(h)) return h;
            return nullptr;
        };
        // Within one app Windows' own order stands (the window the user picked there).
        if (HWND top = top_of_ours()) {
            auto front = windows.find(ids.back());
            auto shown = hwnd_to_id.find(top);
            if (front != windows.end() && shown != hwnd_to_id.end()) {
                auto s = windows.find(shown->second);
                if (s != windows.end() && s->second->pid == front->second->pid) return;
            }
        }
        HWND last = nullptr;
        for (uint64_t id : ids) {
            auto it = windows.find(id);
            if (it == windows.end() || !app_window(*it->second) || it->second->in_move) continue;
            HWND h = it->second->hwnd, top = top_of_ours();
            last = h;
            if (!top || top == h) continue;
            // Right above WSM's top window: below whatever Windows window is above that one.
            HWND after = GetWindow(top, GW_HWNDPREV);
            if (!after || (GetWindowLongPtrW(after, GWL_EXSTYLE) & WS_EX_TOPMOST)) after = HWND_TOP;
            SetWindowPos(h, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        HWND fg = GetForegroundWindow();
        if (activate && last && fg != last && is_ours(fg)) SetForegroundWindow(last);
    }

    void toggle_fullscreen(uint64_t wid) {
        bool now = false;
        if (!toggle_fullscreen_locked(wid, now)) return;
        if (callbacks.on_window_action) {
            proto::WindowActionEvent ev{};
            ev.window_id = wid;
            ev.action = static_cast<uint32_t>(now ? proto::WindowActionKind::Maximize : proto::WindowActionKind::Restore);
            callbacks.on_window_action(ev);
        }
    }

    bool toggle_fullscreen_locked(uint64_t wid, bool& now) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid); if (it == windows.end() || it->second->menu) return false;
        auto& entry = *it->second;
        if (!entry.fullscreen) {
            GetWindowRect(entry.hwnd, &entry.restored_rect);
            entry.restored_style = GetWindowLongPtrW(entry.hwnd, GWL_STYLE);
            MONITORINFO monitor{sizeof(monitor)};
            if (!GetMonitorInfoW(MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
            entry.fullscreen = true;
            SetWindowLongPtrW(entry.hwnd, GWL_STYLE, (entry.restored_style & ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER)) | WS_POPUP);
            SetWindowPos(entry.hwnd, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        } else {
            entry.fullscreen = false;
            SetWindowLongPtrW(entry.hwnd, GWL_STYLE, entry.restored_style);
            const auto display = display_rect(entry);
            SetWindowPos(entry.hwnd, nullptr, entry.restored_rect.left, entry.restored_rect.top,
                display.right - display.left, display.bottom - display.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        layout(entry);
        SetForegroundWindow(entry.hwnd);
        for (auto& [id, child] : windows) if (child->menu && child->pid == entry.pid) {
            const auto rect = display_rect(*child);
            SetWindowPos(child->hwnd, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            layout(*child);
        }
        now = entry.fullscreen;
        return true;
    }

    bool ensure_swapchain(WindowEntry& entry, uint32_t w, uint32_t h) {
        if (w == 0) w = 1;
        if (h == 0) h = 1;
        const bool sizing = resizing(entry);
        if (entry.swap_chain && entry.surface_w == w && entry.surface_h == h &&
            (sizing || (entry.alloc_w == w && entry.alloc_h == h))) {
            return true;
        }
        if (entry.swap_chain) {
            // Live resize: every frame has a new size. Buffers with room to spare (256 px steps) and only the
            // used part shown (SetSourceSize) instead of ResizeBuffers per frame; exact again once it settles.
            ComPtr<IDXGISwapChain2> sc2;
            if (sizing && w <= entry.alloc_w && h <= entry.alloc_h && SUCCEEDED(entry.swap_chain.As(&sc2)) &&
                SUCCEEDED(sc2->SetSourceSize(w, h))) {
                entry.surface_w = w;
                entry.surface_h = h;
                entry.frames_presented = 0;
                layout(entry);
                return true;
            }
            const uint32_t aw = sizing ? (w + 255) / 256 * 256 : w, ah = sizing ? (h + 255) / 256 * 256 : h;
            HRESULT hr = entry.swap_chain->ResizeBuffers(2, aw, ah, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
            if (SUCCEEDED(hr) && ((aw == w && ah == h) || (SUCCEEDED(entry.swap_chain.As(&sc2)) && SUCCEEDED(sc2->SetSourceSize(w, h))))) {
                entry.alloc_w = aw;
                entry.alloc_h = ah;
                entry.surface_w = w;
                entry.surface_h = h;
                entry.frames_presented = 0;     // the buffers are new: the next upload is whole
                layout(entry);
                return true;
            }
            if (SUCCEEDED(hr) && (aw != w || ah != h) &&
                SUCCEEDED(entry.swap_chain->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
                entry.alloc_w = w;
                entry.alloc_h = h;
                entry.surface_w = w;
                entry.surface_h = h;
                entry.frames_presented = 0;
                layout(entry);
                return true;
            }
            entry.swap_chain.Reset();
        }

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w;
        scd.Height = h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        HRESULT hr = dxgi_factory->CreateSwapChainForComposition(
            d3d_device.Get(), &scd, nullptr, &entry.swap_chain
        );
        if (FAILED(hr)) return false;

        if (!entry.dcomp_target) {
            hr = dcomp_device->CreateTargetForHwnd(entry.hwnd, TRUE, &entry.dcomp_target);
            if (FAILED(hr)) return false;
        }
        if (!entry.dcomp_visual) {
            hr = dcomp_device->CreateVisual(&entry.dcomp_visual);
            if (FAILED(hr)) return false;
        }
        entry.dcomp_visual->SetContent(entry.swap_chain.Get());
        // Scaled windows (Settings > Mac app size, fullscreen): bilinear, not blocky pixels.
        entry.dcomp_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (!entry.root_visual) {
            if (FAILED(dcomp_device->CreateVisual(&entry.root_visual))) return false;
            entry.root_visual->AddVisual(entry.dcomp_visual.Get(), TRUE, nullptr);
        }
        entry.dcomp_target->SetRoot(entry.root_visual.Get());
        dcomp_device->Commit();

        entry.alloc_w = w;
        entry.alloc_h = h;
        entry.surface_w = w;
        entry.surface_h = h;
        layout(entry);
        return true;
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        if (hwnd == self->control_hwnd) {
            if (msg == WM_WSM_CREATE_OR_UPDATE) {
                std::unique_ptr<CreateUpdatePayload> p(reinterpret_cast<CreateUpdatePayload*>(lParam));
                const auto ask = self->handle_create_or_update(p->desc, p->title);
                if (ask) self->send_resize(p->desc.window_id, ask->first, ask->second);
                return 0;
            } else if (msg == WM_TIMER && wParam == kSizeRecheckTimer) {
                self->size_recheck();
                return 0;
            } else if (msg == WM_WSM_DESTROY) {
                uint64_t wid = static_cast<uint64_t>(wParam);
                self->handle_destroy(wid);
                return 0;
            } else if (msg == WM_WSM_QUIT) {
                PostQuitMessage(0);
                return 0;
            } else if (msg == WM_WSM_BADGE) {
                std::unique_ptr<BadgePayload> p(reinterpret_cast<BadgePayload*>(lParam));
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                auto it = self->windows.find(p->window_id);
                if (it != self->windows.end() && (it->second->badge != p->text || it->second->badge_description != p->description)) {
                    it->second->badge = p->text;
                    it->second->badge_description = p->description;
                    self->apply_badge(*it->second);
                }
                return 0;
            } else if (msg == WM_WSM_PROGRESS) {
                const int state = static_cast<int>((lParam >> 16) & 0xff), permille = static_cast<int>(lParam & 0xffff);
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                auto it = self->windows.find(static_cast<uint64_t>(wParam));
                if (it != self->windows.end() && (it->second->progress_state != state || it->second->progress_permille != permille)) {
                    it->second->progress_state = state;
                    it->second->progress_permille = permille;
                    self->apply_progress(*it->second);
                }
                return 0;
            } else if (msg == WM_WSM_ICONIC) {
                HWND target = nullptr;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex); auto it = self->windows.find(static_cast<uint64_t>(wParam)); if (it != self->windows.end()) target = it->second->hwnd; }
                if (target) DwmInvalidateIconicBitmaps(target);
                return 0;
            } else if (msg == WM_WSM_PARK) {
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                self->parked.store(lParam != 0);
                for (auto& [id, entry] : self->windows) {
                    if (!entry->hwnd) continue;
                    if (lParam != 0) ShowWindow(entry->hwnd, SW_HIDE);
                    else if (entry->visible) ShowWindow(entry->hwnd, entry->menu ? SW_SHOWNOACTIVATE : SW_SHOWNA);
                }
                return 0;
            } else if (msg == WM_WSM_FULLSCREEN) {
                bool differs = false;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(static_cast<uint64_t>(wParam));
                  differs = it != self->windows.end() && !it->second->menu && it->second->hwnd &&
                            it->second->fullscreen != (lParam != 0); }
                if (differs) self->toggle_fullscreen(static_cast<uint64_t>(wParam));
                return 0;
            } else if (msg == WM_WSM_RESTACK) {
                std::unique_ptr<RestackPayload> p(reinterpret_cast<RestackPayload*>(lParam));
                self->handle_restack(p->ids, wParam != 0);
                return 0;
            } else if (msg == WM_WSM_RESCALE) {
                // Geometry only arrives when a window changes in the runtime: apply the new
                // scale to the open windows now (size, drawing and input mapping together).
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                self->drawn_scale.store(self->ui_scale.load());
                for (auto& [id, entry] : self->windows) {
                    if (!entry->hwnd) continue;
                    if (!entry->in_move && !entry->fullscreen) {
                        // The scale changed, not the Mac window: not a user resize (no Resize sent to the Mac).
                        const auto display = self->display_rect(*entry);
                        entry->applying = true;
                        SetWindowPos(entry->hwnd, nullptr, display.left, display.top, display.right - display.left,
                                     display.bottom - display.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                        entry->applying = false;
                    }
                    self->layout(*entry);
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        uint64_t wid = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto it = self->hwnd_to_id.find(hwnd);
            if (it != self->hwnd_to_id.end()) wid = it->second;
        }
        if (wid == 0) return DefWindowProcW(hwnd, msg, wParam, lParam);

        if (self->taskbar_created_msg && msg == self->taskbar_created_msg) {   // a new button: put the badge and bar back
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto it = self->windows.find(wid);
            if (it != self->windows.end() && !it->second->badge.empty()) self->apply_badge(*it->second);
            if (it != self->windows.end() && it->second->progress_state) self->apply_progress(*it->second);
            return 0;
        }

        switch (msg) {
            case WM_DWMSENDICONICTHUMBNAIL_: {
                const int max_w = static_cast<int>(HIWORD(lParam)), max_h = static_cast<int>(LOWORD(lParam));
                if (HBITMAP bmp = self->make_iconic_bitmap(wid, max_w, max_h, false)) { DwmSetIconicThumbnail(hwnd, bmp, 0); DeleteObject(bmp); }
                return 0;
            }
            case WM_DWMSENDICONICLIVEPREVIEWBITMAP_: {
                RECT client{}; GetClientRect(hwnd, &client);
                POINT origin{0, 0}; ClientToScreen(hwnd, &origin);
                RECT frame{}; GetWindowRect(hwnd, &frame);
                POINT offset{origin.x - frame.left, origin.y - frame.top};
                if (HBITMAP bmp = self->make_iconic_bitmap(wid, client.right, client.bottom, true)) { DwmSetIconicLivePreviewBitmap(hwnd, bmp, &offset, 0); DeleteObject(bmp); }
                return 0;
            }
            case WM_DROPFILES: {
                HDROP drop = reinterpret_cast<HDROP>(wParam);
                std::vector<std::wstring> paths;
                const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count && i < 64; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    std::wstring path(len, L'\0');
                    if (len && DragQueryFileW(drop, i, path.data(), len + 1)) paths.push_back(path);
                }
                DragFinish(drop);
                if (!paths.empty() && self->callbacks.on_files_dropped) self->callbacks.on_files_dropped(wid, paths);
                return 0;
            }
            case WM_CLOSE:
                if (self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Close);
                    self->callbacks.on_window_action(ev);
                }
                return 0;
            case WM_SETFOCUS:
            case WM_KILLFOCUS: {
                bool focused = (msg == WM_SETFOCUS);
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    if (auto it = self->windows.find(wid); it != self->windows.end()) {
                        it->second->focused = focused;
                    }
                }
                if (focused && self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Focus);
                    self->callbacks.on_window_action(ev);
                }
                if (!focused && self->callbacks.on_focus_lost) {
                    bool to_own = false;   // focus moving to another app window keeps keys held
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      to_own = wParam && self->hwnd_to_id.count(reinterpret_cast<HWND>(wParam)) != 0; }
                    if (!to_own) self->callbacks.on_focus_lost(wid);
                }
                break;
            }
            case WM_NCCALCSIZE:
                // A borderless popup that has WS_THICKFRAME only for Snap: the client area is the whole window.
                // Maximized, Windows places the window past the monitor by the (invisible) frame: pull it back
                // to the work area so the taskbar stays visible and nothing is cut off.
                if (wParam && (GetWindowLongW(hwnd, GWL_STYLE) & (WS_POPUP | WS_THICKFRAME)) == (WS_POPUP | WS_THICKFRAME)) {
                    if (IsZoomed(hwnd)) {
                        auto* np = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                        MONITORINFO mi{sizeof(mi)};
                        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) np->rgrc[0] = mi.rcWork;
                    }
                    return 0;
                }
                break;
            case WM_NCHITTEST:
                if (self->callbacks.hit_caption && (GetWindowLongW(hwnd, GWL_STYLE) & WS_POPUP)) {
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    if (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) {
                        if (!self->map_point(wid, pt.x, pt.y)) return HTCLIENT;
                        return self->callbacks.hit_caption(wid, pt.x, pt.y) == HTTRANSPARENT ? HTTRANSPARENT : HTCLIENT;
                    }
                    if (self->callbacks.on_resize) {
                        // Invisible resize grips just inside every edge (window_resize.hpp: 6 px sides and
                        // bottom, 4 px top above the Mac title bar, 16 px diagonal corners, x DPI scale).
                        std::lock_guard<std::recursive_mutex> lock(self->mutex);
                        auto it = self->windows.find(wid);
                        if (it != self->windows.end() && !it->second->menu && !it->second->fullscreen && !IsZoomed(hwnd)) {
                            RECT client{}; GetClientRect(hwnd, &client);
                            const float dpi = static_cast<float>(GetDpiForWindow(hwnd)) / 96.0f;
                            const int hit = resize::hit_test(client.right, client.bottom, pt.x, pt.y,
                                                             resize::bands_for_scale(dpi > 0 ? dpi : self->drawn_scale.load()));
                            if (hit != resize::kNone) return hit;
                        }
                    }
                    if (!self->map_point(wid, pt.x, pt.y)) return HTCLIENT;
                    {   // The Mac window's traffic lights (AX rects), drawn by the host: the buttons are Windows', not the app's.
                        std::lock_guard<std::recursive_mutex> lock(self->mutex);
                        auto it = self->windows.find(wid);
                        if (it != self->windows.end() && !it->second->menu && !IsIconic(hwnd)) {
                            const auto light = lights::hit(it->second->lights, pt.x, pt.y);
                            if (light == lights::kClose) return HTCLOSE;
                            if (light == lights::kMin) return HTMINBUTTON;
                            if (light == lights::kZoom) return HTMAXBUTTON;
                        }
                    }
                    int ht =self->callbacks.hit_caption(wid, pt.x, pt.y);
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      if (self->windows.at(wid)->fullscreen && ht == HTCAPTION) return HTCLIENT; }
                    return ht ? ht : HTCLIENT;
                }
                break;
            case WM_SETCURSOR:
                // A borderless popup (no WS_THICKFRAME) gets no sizing cursor from DefWindowProc, even when
                // WM_NCHITTEST says HTLEFT...: show it here, so the edges are seen to resize.
                if (reinterpret_cast<HWND>(wParam) == hwnd) {
                    LPCWSTR id = nullptr;
                    switch (resize::cursor_for(static_cast<short>(LOWORD(lParam)))) {
                        case resize::Cursor::SizeWE: id = IDC_SIZEWE; break;
                        case resize::Cursor::SizeNS: id = IDC_SIZENS; break;
                        case resize::Cursor::SizeNWSE: id = IDC_SIZENWSE; break;
                        case resize::Cursor::SizeNESW: id = IDC_SIZENESW; break;
                        default: break;
                    }
                    if (id) { SetCursor(LoadCursorW(nullptr, id)); return TRUE; }
                }
                break;
            case WM_NCLBUTTONDOWN:
                if (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE) {
                    self->lights_state(wid, true, wParam == HTCLOSE ? lights::kClose : wParam == HTMINBUTTON ? lights::kMin : lights::kZoom);
                    return 0;   // acts on the release, like a button
                }
                if (wParam == HTLEFT || wParam == HTRIGHT || wParam == HTBOTTOM || wParam == HTBOTTOMLEFT ||
                    wParam == HTBOTTOMRIGHT || wParam == HTTOP || wParam == HTTOPLEFT || wParam == HTTOPRIGHT) {
                    // A borderless popup has no sizing frame: start Windows' size loop for that
                    // edge (SC_SIZE + WMSZ_*, which is the hit-test code minus 9).
                    SendMessageW(hwnd, WM_SYSCOMMAND, SC_SIZE + (wParam - 9), lParam);
                    return 0;
                }
                if (wParam == HTCAPTION && self->callbacks.on_mouse_button) {
                    // Decide drag vs. click before forwarding to macOS: sending mouse-down to
                    // the guest first let macOS start dragging the window inside its own screen
                    // at the same time Windows moved the host HWND.
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    bool drag = DragDetect(hwnd, pt) != FALSE;
                    // GetAsyncKeyState reads the physical button; the primary one is the right one
                    // when the buttons are swapped for left-handed use.
                    const int primary = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
                    if (drag && (GetAsyncKeyState(primary) & 0x8000))
                        return DefWindowProcW(hwnd, msg, wParam, lParam);   // still held: move the window
                    // Released without dragging: forward the click to the app so title-bar
                    // buttons, tabs and fields still respond normally.
                    POINT cpt = pt;
                    ScreenToClient(hwnd, &cpt);
                    self->map_point(wid, cpt.x, cpt.y);
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid;
                    ev.x = cpt.x;
                    ev.y = cpt.y;
                    ev.button = 0;
                    ev.modifiers = current_modifiers();
                    ev.pressed = 1;
                    self->callbacks.on_mouse_button(ev);
                    ev.pressed = 0;
                    self->callbacks.on_mouse_button(ev);
                    return 0;
                }
                break;
            case WM_NCRBUTTONDOWN: case WM_NCRBUTTONUP: case WM_NCRBUTTONDBLCLK:
            case WM_NCMBUTTONDOWN: case WM_NCMBUTTONUP: case WM_NCMBUTTONDBLCLK:
                if (self->callbacks.on_mouse_button) {
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    if (!self->map_point(wid, pt.x, pt.y)) return 0;
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid; ev.x = pt.x; ev.y = pt.y;
                    ev.button = (msg == WM_NCRBUTTONDOWN || msg == WM_NCRBUTTONUP || msg == WM_NCRBUTTONDBLCLK) ? 1 : 2;
                    ev.pressed = msg != WM_NCRBUTTONUP && msg != WM_NCMBUTTONUP;
                    ev.clicks = (msg == WM_NCRBUTTONDBLCLK || msg == WM_NCMBUTTONDBLCLK) ? 2 : 1;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_button(ev);
                }
                return 0;
            case WM_NCLBUTTONUP:
                if (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE) {
                    lights::Light pressed = lights::kNone;
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      auto it = self->windows.find(wid);
                      if (it != self->windows.end()) pressed = it->second->lights_pressed; }
                    const lights::Light up = wParam == HTCLOSE ? lights::kClose : wParam == HTMINBUTTON ? lights::kMin : lights::kZoom;
                    self->lights_state(wid, true, lights::kNone);
                    if (pressed != up) return 0;   // pressed on another button (or elsewhere): no click
                    if (wParam == HTCLOSE) { if (self->callbacks.on_traffic_light) self->callbacks.on_traffic_light(wid, 0); }
                    else if (wParam == HTMINBUTTON) {
                        if (self->callbacks.on_traffic_light) self->callbacks.on_traffic_light(wid, 1);   // the Mac window too
                        ShowWindow(hwnd, SW_MINIMIZE);
                    } else self->toggle_fullscreen(wid);
                    return 0;
                }
                break;
            case WM_NCMOUSEMOVE:
                if (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE) {
                    lights::Light keep = lights::kNone;
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      auto it = self->windows.find(wid);
                      if (it != self->windows.end()) keep = it->second->lights_pressed; }
                    self->lights_state(wid, true, keep);
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0};
                    TrackMouseEvent(&tme);
                } else self->lights_state(wid, false, lights::kNone);
                break;
            case WM_NCMOUSELEAVE:
                self->lights_state(wid, false, lights::kNone);
                break;
            case WM_NCLBUTTONDBLCLK: {
                // As in any Windows app: a double-click on the title bar maximizes the window (to the
                // work area; the Mac window follows like for Win+Up) or restores it. The Mac only had
                // the first click, so its own double-click action (zoom or minimize) does not run too.
                if (wParam != HTCAPTION) return 0;
                bool ok = false;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  ok = it != self->windows.end() && !it->second->menu && !it->second->fullscreen; }
                if (ok) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            case WM_ENTERSIZEMOVE:
            case WM_EXITSIZEMOVE: {
                // While the user drags, Windows owns the position: runtime updates must not
                // move the window back under the mouse (that made drags stutter).
                int ended_edge = 0; RECT last{};
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    if (auto it = self->windows.find(wid); it != self->windows.end()) {
                        auto& e = *it->second;
                        e.in_move = (msg == WM_ENTERSIZEMOVE);
                        if (msg == WM_EXITSIZEMOVE && e.sizing_edge) {
                            ended_edge = e.sizing_edge;
                            e.sizing_edge = 0;
                            e.preview_until_ms = steady_ms() + 1500;   // the Mac's last frames are still coming
                            GetWindowRect(hwnd, &last);
                            // The next geometry update from the runtime (~100 ms) sets the final
                            // size and place: the runtime may have refused the size (fixed-size
                            // windows, minimum sizes). Snapping now would flash the old size.
                        }
                    }
                }
                if (msg == WM_EXITSIZEMOVE && !ended_edge) {
                    // Moved (or snapped by the drag) rather than edge-sized: if Windows left it at a
                    // size other than the Mac window's, the Mac takes it.
                    bool ask = false; int aw = 0, ah = 0;
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      auto it = self->windows.find(wid);
                      if (it != self->windows.end()) {
                          auto& e = *it->second;
                          if (!e.applying && !e.fullscreen && !e.menu && !IsIconic(hwnd)) ask = self->windows_sized(e, aw, ah);
                      } }
                    if (ask) self->send_resize(wid, aw, ah);
                }
                if (ended_edge && self->callbacks.on_resize) {
                    const float k = self->drawn_scale.load();
                    self->callbacks.on_resize(wid, 2, ended_edge, std::lround(last.left / k), std::lround(last.top / k),
                                              std::lround((last.right - last.left) / k), std::lround((last.bottom - last.top) / k));
                }
                break;
            }
            case WM_SIZING: {
                if (!self->callbacks.on_resize) break;
                RECT* r = reinterpret_cast<RECT*>(lParam);
                const int edge = static_cast<int>(wParam);
                {
                    // Not bigger than the Mac's screen: the Mac would clamp it, and the window would jump back.
                    const float k0 = self->drawn_scale.load();
                    const int gw = self->guest_screen_w.load(), gh = self->guest_screen_h.load();
                    const LONG mw = gw > 0 ? std::lround(gw * k0) : 0, mh = gh > 0 ? std::lround(gh * k0) : 0;
                    if (mw > 0 && r->right - r->left > mw) {
                        if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) r->left = r->right - mw; else r->right = r->left + mw;
                    }
                    if (mh > 0 && r->bottom - r->top > mh) {
                        if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) r->top = r->bottom - mh; else r->bottom = r->top + mh;
                    }
                }
                int phase = 1;
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    auto it = self->windows.find(wid);
                    if (it == self->windows.end() || it->second->menu || it->second->fullscreen) break;
                    auto& e = *it->second;
                    if (!e.sizing_edge) { e.sizing_edge = edge; phase = 0; }
                    e.anchor_right = edge == WMSZ_LEFT || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_TOPLEFT;
                    e.anchor_bottom = edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT;
                }
                const float k = self->drawn_scale.load();
                self->callbacks.on_resize(wid, phase, edge, std::lround(r->left / k), std::lround(r->top / k),
                                          std::lround((r->right - r->left) / k), std::lround((r->bottom - r->top) / k));
                break;
            }
            case WM_MOVE:
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  if (it != self->windows.end() && (it->second->fullscreen || it->second->sizing_edge)) return 0; }
                if (self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Move);
                    const float k = self->drawn_scale.load();
                    ev.arg1 = std::lround(static_cast<short>(LOWORD(lParam)) / k);
                    ev.arg2 = std::lround(static_cast<short>(HIWORD(lParam)) / k);
                    self->callbacks.on_window_action(ev);
                }
                break;
            case WM_SIZE: {
                // Sizes Windows chose itself (Snap, Maximize, the window menu, Win+arrows) go
                // to the runtime, which resizes the Mac window to match (#154). Not the
                // runtime's own geometry, an edge drag (its own path) or fullscreen. A snap by
                // dragging the title bar arrives while the move loop runs: WM_EXITSIZEMOVE sends it.
                bool ask = false, restored = false; int aw = 0, ah = 0;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  if (it != self->windows.end()) {
                      self->layout(*it->second);
                      auto& e = *it->second;
                      if (wParam == SIZE_MINIMIZED) e.was_minimized = true;
                      else if (e.was_minimized) { e.was_minimized = false; restored = true; }
                      if (!e.applying && !e.in_move && !e.fullscreen && !e.menu && wParam != SIZE_MINIMIZED)
                          ask = self->windows_sized(e, aw, ah);
                  } }
                if (restored && self->callbacks.on_traffic_light) self->callbacks.on_traffic_light(wid, 3);   // back from the taskbar: the Mac window too
                if (ask) self->send_resize(wid, aw, ah);
                break;
            }
            case WM_GETMINMAXINFO: {
                // The Mac app's own limits (learned when it refused a size) become the Windows window's
                // minimum and maximum size, so Snap/drag does not promise a size the Mac cannot have.
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                auto it = self->windows.find(wid);
                if (it == self->windows.end() || it->second->menu || it->second->fullscreen) break;
                auto* mm = reinterpret_cast<MINMAXINFO*>(lParam);
                // Maximized (Win+Up, a drag to the top of the screen): the monitor's work area, as for
                // any window. These windows have no caption, and for those Windows' default is the
                // whole monitor, over the taskbar: maximizing looked like fullscreen.
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                    mm->ptMaxPosition = {mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top};
                    mm->ptMaxSize = {mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top};
                }
                if (!it->second->limits.any()) return 0;
                const auto t = sync::track_limits(it->second->limits, self->drawn_scale.load());
                if (t.min_w > 0) mm->ptMinTrackSize.x = t.min_w;
                if (t.min_h > 0) mm->ptMinTrackSize.y = t.min_h;
                if (t.max_w > 0) { mm->ptMaxTrackSize.x = std::max<LONG>(t.max_w, mm->ptMinTrackSize.x); mm->ptMaxSize.x = std::min<LONG>(mm->ptMaxSize.x, mm->ptMaxTrackSize.x); }
                if (t.max_h > 0) { mm->ptMaxTrackSize.y = std::max<LONG>(t.max_h, mm->ptMinTrackSize.y); mm->ptMaxSize.y = std::min<LONG>(mm->ptMaxSize.y, mm->ptMaxTrackSize.y); }
                return 0;
            }
            case WM_DPICHANGED: {
                // Moved to a monitor with another DPI. The window's pixel size is the Mac window's
                // size x the UI scale, whatever the monitor: ignore Windows' suggested rectangle
                // (taking it would be read as a user resize and resize the Mac window).
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                auto it = self->windows.find(wid);
                if (it != self->windows.end()) self->layout(*it->second);
                return 0;
            }
            case WM_MOUSEMOVE:
                // A drag from this Mac window reached Windows (docs/drag-out.md): Windows takes it over.
                if ((wParam & MK_LBUTTON) && !self->dragging_out && self->callbacks.drag_out && GetCapture() == hwnd &&
                    self->outside_app_windows(hwnd, lParam)) {
                    if (auto d = self->callbacks.drag_out(wid)) { self->run_drag_out(std::move(*d)); return 0; }
                }
                if (self->callbacks.on_mouse_move) {
                    proto::InputMouseMoveEvent ev{};
                    ev.window_id = wid;
                    ev.x = GET_X_LPARAM(lParam);
                    ev.y = GET_Y_LPARAM(lParam);
                    self->map_point(wid, ev.x, ev.y);
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_move(ev);
                }
                return 0;
            case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: {
                const bool pressed = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP;
                {
                    // A sheet or dialog is open on this window: as on Windows (and the Mac, which
                    // ignores the click), the press flashes that window and gives it the focus.
                    HWND modal = nullptr;
                    {
                        std::lock_guard<std::recursive_mutex> lock(self->mutex);
                        auto it = self->windows.find(wid);
                        if (it != self->windows.end()) {
                            if (pressed) { modal = self->modal_child(wid); it->second->swallow_up = modal != nullptr; }
                            else if (it->second->swallow_up) { it->second->swallow_up = false; return 0; }
                        }
                    }
                    if (modal) {
                        FLASHWINFO fi{sizeof(fi), modal, FLASHW_CAPTION, 3, 70};
                        FlashWindowEx(&fi);
                        MessageBeep(MB_OK);
                        SetForegroundWindow(modal);
                        return 0;
                    }
                }
                // Keep receiving moves while a button is held (drags that leave the window).
                if (pressed) SetCapture(hwnd);
                else if (!(wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) ReleaseCapture();
                if (self->callbacks.on_mouse_button) {
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid;
                    ev.x = GET_X_LPARAM(lParam);
                    ev.y = GET_Y_LPARAM(lParam);
                    if (!self->map_point(wid, ev.x, ev.y) && pressed) return 0;
                    ev.button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) ? 0
                              : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK) ? 1 : 2;
                    ev.pressed = pressed ? 1 : 0;
                    ev.clicks = (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK) ? 2 : 1;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_button(ev);
                }
                return 0;
            }
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:   // touchpad sideways swipe, tilt wheel
                if (self->callbacks.on_scroll) {
                    proto::InputScrollEvent ev{};
                    ev.window_id = wid;
                    POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &point);
                    ev.x = point.x; ev.y = point.y;
                    if (!self->map_point(wid, ev.x, ev.y)) return 0;
                    const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / static_cast<float>(WHEEL_DELTA);
                    (msg == WM_MOUSEHWHEEL ? ev.delta_x : ev.delta_y) = delta;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_scroll(ev);
                }
                return 0;
            case WM_CHAR: {
                const bool text = self->packet_pending;       // produced by a VK_PACKET key-down
                self->packet_pending = false;
                if (text) self->push_text_unit(wid, static_cast<wchar_t>(wParam));
                return 0;
            }
            case WM_IME_CHAR:                                  // a character composed by an IME
                self->push_text_unit(wid, static_cast<wchar_t>(wParam));
                return 0;
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
                if (wParam == VK_PACKET) {
                    // Unicode text (SendInput KEYEVENTF_UNICODE), not a physical key: the character itself
                    // arrives as WM_CHAR (on_text).
                    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) self->packet_pending = true;
                    return 0;
                }
                // A key an input method took anyway: which one it was is in the scan code.
                if (wParam == VK_PROCESSKEY) {
                    wParam = process_key_vk(lParam);
                    if (!wParam) return 0;
                }
                // AltGr (Croatian, German ... layouts: @ [ ] { } \ | €) arrives as a fake Left
                // Ctrl immediately followed by Right Alt with the same timestamp. Ctrl is Command
                // in the runtime, so AltGr+V reached macOS as Command+Option+V, a shortcut, and
                // nothing was typed. Drop the fake Ctrl: macOS gets Option, its own AltGr.
                if (wParam == VK_CONTROL && !(lParam & (1 << 24))) {
                    MSG next{};
                    if (PeekMessageW(&next, hwnd, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) &&
                        (next.message == msg || next.message == (msg == WM_KEYDOWN ? WM_SYSKEYDOWN : msg == WM_KEYUP ? WM_SYSKEYUP : msg)) &&
                        next.wParam == VK_MENU && (next.lParam & (1 << 24)) &&
                        next.time == static_cast<DWORD>(GetMessageTime()))
                        return 0;
                }
                if (wParam == VK_F11 || (wParam == VK_RETURN && (lParam & (1u << 29)))) {
                    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lParam & (1u << 30))) self->toggle_fullscreen(wid);
                    return 0;
                }
                if (wParam == VK_ESCAPE) {
                    bool consume = false, exit = false;
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      auto it = self->windows.find(wid);
                      if (it != self->windows.end()) {
                          auto& entry = *it->second;
                          consume = entry.fullscreen || entry.suppress_escape_release;
                          exit = entry.fullscreen && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
                          if (exit) entry.suppress_escape_release = true;
                          if (msg == WM_KEYUP || msg == WM_SYSKEYUP) entry.suppress_escape_release = false;
                      } }
                    if (exit) self->toggle_fullscreen(wid);
                    if (consume) return 0;
                }
                if (self->callbacks.on_key) {
                    proto::InputKeyEvent ev{};
                    ev.window_id = wid;
                    ev.vk_code = static_cast<uint32_t>(wParam);
                    ev.mac_keycode = vk_to_mac_keycode(ev.vk_code);
                    ev.modifiers = current_modifiers();
                    ev.pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) ? 1 : 0;
                    ev.repeat = (ev.pressed && ((lParam & (1 << 30)) != 0)) ? 1 : 0;
                    self->callbacks.on_key(ev);
                }
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    // Returns a size the Mac window should be given (Windows' size is the authority), to be sent
    // by the caller once the lock is released: the runtime answers by moving windows.
    // Caller holds the mutex. A visible modal window (sheet, dialog, modal panel) this window owns, or nullptr.
    HWND modal_child(uint64_t wid) const {
        for (const auto& [id, e] : windows)
            if (e->owner_id == wid && e->modal && e->hwnd && IsWindowVisible(e->hwnd)) return e->hwnd;
        return nullptr;
    }

    // Caller holds the mutex. The HWND that should own a window (desc.parent_window_id), or nullptr.
    HWND owner_hwnd_for(uint64_t parent_id, uint64_t self_id) const {
        if (!parent_id || parent_id == self_id) return nullptr;
        auto it = windows.find(parent_id);
        if (it == windows.end() || !it->second->hwnd || it->second->menu) return nullptr;
        // Never a cycle (Windows would hang on it): the parent must not be owned by this window.
        for (uint64_t up = it->second->owner_id, n = 0; up && n < 64; ++n) {
            if (up == self_id) return nullptr;
            auto u = windows.find(up);
            up = u == windows.end() ? 0 : u->second->owner_id;
        }
        return it->second->hwnd;
    }

    // Caller holds the mutex. An owned window stays in front of its owner, is minimized and restored
    // with it and has no taskbar button of its own; let go (owner closed) it gets its button back.
    void set_owner(WindowEntry& e, uint64_t parent_id) {
        if (e.menu || !e.hwnd) return;
        HWND owner = owner_hwnd_for(parent_id, e.window_id);
        const uint64_t id = owner ? parent_id : 0;
        if (id == e.owner_id) return;
        e.owner_id = id;
        SetWindowLongPtrW(e.hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
        const LONG_PTR ex = GetWindowLongPtrW(e.hwnd, GWL_EXSTYLE);
        const LONG_PTR want = owner || !e.app_window ? (ex & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW)) : (ex | WS_EX_APPWINDOW);
        if (want == ex) return;
        // The taskbar reads WS_EX_APPWINDOW when a window is shown: hide it and show it again.
        const bool shown = IsWindowVisible(e.hwnd) != FALSE;
        if (shown) ShowWindow(e.hwnd, SW_HIDE);
        SetWindowLongPtrW(e.hwnd, GWL_EXSTYLE, want);
        if (shown) ShowWindow(e.hwnd, SW_SHOWNA);
    }

    std::optional<std::pair<int, int>> handle_create_or_update(const proto::WindowDescriptor& desc, const std::string& title) {
        std::optional<std::pair<int, int>> ask_mac;
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(desc.window_id);
        if (it == windows.end()) {
            auto entry = std::make_unique<WindowEntry>();
            entry->window_id = desc.window_id;
            entry->pid = desc.pid;
            entry->title = title;
            entry->bounds = desc.bounds;
            entry->visible = desc.visible != 0;

            // Popup = the guest draws its own window chrome (macOS title bar, traffic lights);
            // Windows adds rounded corners and a shadow. Menu = transient, never takes focus.
            const bool popup = (desc.style_flags & (1u << 3)) != 0;
            const bool menu = (desc.style_flags & (1u << 6)) != 0;
            entry->menu = menu;
            // WS_MAXIMIZEBOX: Win+Up, the window menu's Maximize and the Snap Layouts flyout over the green
            // button (HTMAXBUTTON) work as for any window; menus and popovers are not maximizable.
            // A sheet, dialog or panel of another streamed window: owned by it (no taskbar button).
            HWND owner = menu ? nullptr : owner_hwnd_for(desc.parent_window_id, desc.window_id);
            DWORD style = popup ? (WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | (menu ? 0 : WS_MAXIMIZEBOX)) : WS_OVERLAPPEDWINDOW;
            // WS_THICKFRAME: Windows only snaps (Win+Left/Right/Up/Down, drag to a screen edge, Snap Layouts,
            // FancyZones, tiling tools) windows that are sizable. WM_NCCALCSIZE below gives the frame no width,
            // so nothing is drawn: the window still looks borderless.
            if (popup && !menu && !owner) style |= WS_THICKFRAME;
            DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP;
            entry->app_window = popup && !menu;
            entry->modal = (desc.style_flags & (1u << 4)) != 0;
            entry->owner_id = owner ? desc.parent_window_id : 0;
            if (menu) ex_style |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
            else if (popup && !owner) ex_style |= WS_EX_APPWINDOW;

            const auto display = display_rect(*entry);
            int w = display.right > display.left ? display.right - display.left : 800;
            int h = display.bottom > display.top ? display.bottom - display.top : 600;
            std::wstring wtitle = utf8_to_wide(title.empty() ? "macOS Application (WSM)" : title);

            HWND hwnd = CreateWindowExW(
                ex_style, L"WsmRootlessWindowClass", wtitle.c_str(), style,
                display.left, display.top, w, h,
                owner, nullptr, GetModuleHandleW(nullptr), nullptr
            );
            if (!hwnd) return ask_mac;
            // No Windows input method here (#271): Pinyin and the others keep every key to compose
            // their own text. The keys go to macOS as they are, and its own input method does the
            // composing. Text that isn't typed on a keyboard still arrives as VK_PACKET (on_text).
            disable_windows_ime(hwnd);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            if (popup) {
                // The window's shape comes from its own pixels (transparent corners cut by the
                // streamer to macOS's radius), so Windows must not round or frame it.
                DWORD corner = 1 /*DWMWCP_DONOTROUND*/;
                DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
                DWORD border = 0xFFFFFFFE /*DWMWA_COLOR_NONE*/;
                DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));
            }
            if (!menu && iconic_enabled.load()) {
                // We draw the thumbnail ourselves (see make_iconic_bitmap).
                const BOOL yes = TRUE;
                DwmSetWindowAttribute(hwnd, 10 /*DWMWA_HAS_ICONIC_BITMAP*/, &yes, sizeof(yes));
                DwmSetWindowAttribute(hwnd, 7 /*DWMWA_FORCE_ICONIC_REPRESENTATION*/, &yes, sizeof(yes));
            }
            entry->hwnd = hwnd;
            register_drop_target(*entry, desc.window_id);
            ensure_swapchain(*entry, static_cast<uint32_t>(w), static_cast<uint32_t>(h));

            hwnd_to_id[hwnd] = desc.window_id;
            if (entry->visible && !parked.load()) {
                ShowWindow(hwnd, menu ? SW_SHOWNOACTIVATE : SW_SHOW);
                if (!menu) SetForegroundWindow(hwnd);
            }
            windows[desc.window_id] = std::move(entry);
        } else {
            auto& entry = *it->second;
            // The window list arrives ~10x a second, mostly unchanged: touch the HWND only for
            // real changes, and never reposition it while the user is dragging it.
            if (entry.title != title) {
                entry.title = title;
                SetWindowTextW(entry.hwnd, utf8_to_wide(title).c_str());
            }
            entry.visible = desc.visible != 0;
            entry.modal = (desc.style_flags & (1u << 4)) != 0;
            set_owner(entry, desc.parent_window_id);
            entry.bounds = desc.bounds;
            if (entry.bounds.width != entry.mac_w || entry.bounds.height != entry.mac_h) {
                entry.mac_w = entry.bounds.width; entry.mac_h = entry.bounds.height;
                entry.mac_size_ms = steady_ms();
            }
            reconcile_size(entry, ask_mac);
            if (!entry.in_move) entry.anchor_right = entry.anchor_bottom = false;   // an edge drag has settled
            layout(entry);
            if (!entry.visible || parked.load()) { if (IsWindowVisible(entry.hwnd)) ShowWindow(entry.hwnd, SW_HIDE); }
            else if (!IsWindowVisible(entry.hwnd)) ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        }
        return ask_mac;
    }

    // Caller holds the mutex (compositor thread). The Mac window's size against the Windows window's:
    // one decision, unit tested with fake Macs (window_sync.hpp). Windows is authoritative for a size it
    // just chose; the Mac is asked at most twice per size; a size it refused is never asked again; then
    // the Windows window follows the Mac once (an echo, not a new user size), or, snapped/maximized,
    // shows it 1:1 in the middle on black. From every window-list update, and from the recheck timer
    // while the answer is pending (the runtime reports a frame only when it changes).
    void reconcile_size(WindowEntry& entry, std::optional<std::pair<int, int>>& ask_mac) {
        RECT cur{};
        GetWindowRect(entry.hwnd, &cur);
        const auto display = display_rect(entry);
        const bool same = cur.left == display.left && cur.top == display.top &&
                          cur.right == display.right && cur.bottom == display.bottom;
        if (same) { entry.letterbox = false; return; }
        // Never reposition it while the user is dragging it.
        if (entry.in_move || entry.fullscreen || entry.menu) return;
        sync::MacReport rep = size_report(entry);
        const auto out = sync::reconcile_mac_report(entry.size_sync, rep, entry.letterbox);
        if (out.ask_mac) ask_mac = std::make_pair(out.ask_w, out.ask_h);
        if (out.learned.any()) entry.limits = out.learned;
        entry.letterbox = out.letterbox;
        if (out.place_windows) {
            entry.applying = true;
            SetWindowPos(entry.hwnd, nullptr, display.left, display.top,
                         display.right - display.left, display.bottom - display.top,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
            entry.applying = false;
        }
        if (sync::needs_recheck(size_report(entry), entry.letterbox)) arm_size_recheck();
    }
    sync::MacReport size_report(const WindowEntry& entry) {
        const float k = drawn_scale.load();
        RECT c{}; GetClientRect(entry.hwnd, &c);
        sync::MacReport rep;
        rep.mac_w = entry.bounds.width; rep.mac_h = entry.bounds.height;
        rep.win_w = static_cast<int>(std::lround(c.right / k)); rep.win_h = static_cast<int>(std::lround(c.bottom / k));
        rep.zoomed = windows_placed_it(entry.hwnd);   // maximized or snapped
        rep.now_ms = steady_ms();
        rep.windows_size_ms = entry.windows_size_ms;
        rep.windows_wins_ms = kWindowsWinsMs;
        rep.mac_size_ms = entry.mac_size_ms;
        return rep;
    }
    void arm_size_recheck() {
        if (control_hwnd && !recheck_armed) recheck_armed = SetTimer(control_hwnd, kSizeRecheckTimer, kSizeRecheckMs, nullptr) != 0;
    }
    // WM_TIMER on the control window: the windows still waiting are looked at again with the Mac's
    // last report. The timer stops once none is.
    void size_recheck() {
        std::vector<std::pair<uint64_t, std::pair<int, int>>> asks;
        bool pending = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            for (auto& [wid, e] : windows) {
                auto& entry = *e;
                if (!entry.hwnd || entry.fullscreen || entry.menu || entry.in_move || IsIconic(entry.hwnd)) continue;
                if (!sync::needs_recheck(size_report(entry), entry.letterbox)) continue;
                const bool before = entry.letterbox;
                std::optional<std::pair<int, int>> ask;
                reconcile_size(entry, ask);
                if (ask) asks.emplace_back(wid, *ask);
                if (entry.letterbox != before) layout(entry);
                pending = pending || sync::needs_recheck(size_report(entry), entry.letterbox);
            }
            if (!pending) { KillTimer(control_hwnd, kSizeRecheckTimer); recheck_armed = false; }
        }
        for (const auto& [wid, a] : asks) send_resize(wid, a.first, a.second);
    }

    void handle_destroy(uint64_t wid) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid);
        if (it == windows.end()) return;
        HWND hwnd = it->second->hwnd;
        // Windows destroys owned windows with their owner: windows it owns that the runtime still
        // shows are let go first.
        for (auto& [oid, other] : windows)
            if (oid != wid && other->owner_id == wid) set_owner(*other, 0);
        hwnd_to_id.erase(hwnd);
        if (hwnd && it->second->drop_registered) RevokeDragDrop(hwnd);
        if (hwnd) DestroyWindow(hwnd);
        windows.erase(it);
    }
};

RootlessCompositor::RootlessCompositor() : impl_(std::make_unique<Impl>()) {
    wchar_t v[16] = {};
    if (GetEnvironmentVariableW(L"WSM_RESIZE_PREVIEW", v, 16)) {
        if (!wcscmp(v, L"none") || !wcscmp(v, L"0")) impl_->resize_preview.store(0);
        else if (!wcscmp(v, L"fill")) impl_->resize_preview.store(2);
        else impl_->resize_preview.store(1);
    }
}

void RootlessCompositor::set_guest_screen(int width_points, int height_points) {
    impl_->guest_screen_w.store(std::max(0, width_points));
    impl_->guest_screen_h.store(std::max(0, height_points));
}
void RootlessCompositor::set_resize_preview(int mode) { impl_->resize_preview.store(std::clamp(mode, 0, 2)); }

void RootlessCompositor::set_ui_scale(float scale) {
    const float k = std::clamp(scale, 1.0f, 3.0f);
    if (impl_->ui_scale.exchange(k) == k) return;
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_RESCALE, 0, 0);
    else impl_->drawn_scale.store(k);   // before start(): no windows yet
}
float RootlessCompositor::ui_scale() const { return impl_->drawn_scale.load(); }

void RootlessCompositor::set_frame_density(float pixels_per_point) {
    if (pixels_per_point > 0.1f && pixels_per_point < 8.0f) impl_->frame_density.store(pixels_per_point);
}

void RootlessCompositor::set_parked(bool parked) {
    impl_->parked.store(parked);
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_PARK, 0, parked ? 1 : 0);
}

void RootlessCompositor::set_native_resample(bool on) {
    if (impl_->native_resample.exchange(on) == on) return;
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_RESCALE, 0, 0);     // re-layout every window
}
bool RootlessCompositor::native_resample() const { return impl_->native_resample.load(); }
bool RootlessCompositor::window_native_info(uint64_t window_id, int& native_w, int& native_h, int& frame_w, int& frame_h) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end() || !it->second->native_shown) return false;
    native_w = static_cast<int>(it->second->native_w); native_h = static_cast<int>(it->second->native_h);
    frame_w = static_cast<int>(it->second->surface_w); frame_h = static_cast<int>(it->second->surface_h);
    return true;
}

void RootlessCompositor::set_iconic_thumbnails(bool on) {
    impl_->iconic_enabled.store(on);
    // Existing windows: tell DWM whether to ask us for bitmaps.
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    for (auto& kv : impl_->windows) {
        auto& e = *kv.second;
        if (!e.hwnd || e.menu) continue;
        const BOOL v = on ? TRUE : FALSE;
        DwmSetWindowAttribute(e.hwnd, 10 /*DWMWA_HAS_ICONIC_BITMAP*/, &v, sizeof(v));
        DwmSetWindowAttribute(e.hwnd, 7 /*DWMWA_FORCE_ICONIC_REPRESENTATION*/, &v, sizeof(v));
        if (!on) { e.shadow.clear(); e.shadow.shrink_to_fit(); e.shadow_w = e.shadow_h = 0; e.iconic_seen = false; }
    }
}

bool RootlessCompositor::toggle_all_minimized() {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    std::vector<HWND> candidates;
    for (auto& kv : impl_->windows) {
        auto& e = *kv.second;
        if (e.hwnd && !e.menu && !e.fullscreen && IsWindowVisible(e.hwnd) && !IsIconic(e.hwnd)) candidates.push_back(e.hwnd);
    }
    if (!candidates.empty()) {
        impl_->hidden_by_hotkey = candidates;
        for (HWND h : candidates) ShowWindowAsync(h, SW_MINIMIZE);
        return true;
    }
    for (HWND h : impl_->hidden_by_hotkey) if (IsWindow(h)) ShowWindowAsync(h, SW_RESTORE);
    impl_->hidden_by_hotkey.clear();
    return false;
}

void RootlessCompositor::restack(std::vector<uint64_t> bottom_to_top, bool activate) {
    if (!impl_->control_hwnd || bottom_to_top.empty()) return;
    auto* p = new RestackPayload{std::move(bottom_to_top)};
    if (!PostMessageW(impl_->control_hwnd, WM_WSM_RESTACK, activate ? 1 : 0, reinterpret_cast<LPARAM>(p))) delete p;
}

void RootlessCompositor::set_fullscreen(uint64_t window_id, bool on) {
    // On the window thread: its SetWindowPos calls come back into WM_SIZE, which takes the lock.
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_FULLSCREEN, static_cast<WPARAM>(window_id), on ? 1 : 0);
}

bool RootlessCompositor::window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end() || !it->second->hwnd || !IsWindowVisible(it->second->hwnd) || IsIconic(it->second->hwnd))
        return false;
    RECT r{};
    if (!GetWindowRect(it->second->hwnd, &r)) return false;
    left = r.left; top = r.top; right = r.right; bottom = r.bottom;
    return true;
}
RootlessCompositor::~RootlessCompositor() { stop(); }

bool RootlessCompositor::start(InputCallbacks callbacks, std::string& err) {
    if (impl_->running.load()) return true;
    impl_->callbacks = std::move(callbacks);

    if (!impl_->init_d3d_and_dcomp(err)) {
        return false;
    }

    std::atomic<bool> ready{false};
    impl_->pump_thread = std::thread([this, &ready]() {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        OleInitialize(nullptr);                       // RegisterDragDrop needs OLE (an STA) on the window thread
        impl_->taskbar_created_msg = RegisterWindowMessageW(L"TaskbarButtonCreated");
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = Impl::WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WsmRootlessWindowClass";
        RegisterClassExW(&wc);

        impl_->control_hwnd = CreateWindowExW(
            0, L"WsmRootlessWindowClass", L"WsmControl", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr
        );
        SetWindowLongPtrW(impl_->control_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl_.get()));
        impl_->pump_thread_id = GetCurrentThreadId();
        impl_->running.store(true);
        ready.store(true);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Cleanup remaining windows
        std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
        for (auto& [id, entry] : impl_->windows) {
            if (entry->hwnd) DestroyWindow(entry->hwnd);
        }
        impl_->windows.clear();
        impl_->hwnd_to_id.clear();
        if (impl_->control_hwnd) {
            DestroyWindow(impl_->control_hwnd);
            impl_->control_hwnd = nullptr;
        }
        impl_->running.store(false);
    });

    while (!ready.load()) {
        Sleep(1);
    }
    return true;
}

void RootlessCompositor::stop() {
    if (impl_->control_hwnd) {
        PostMessageW(impl_->control_hwnd, WM_WSM_QUIT, 0, 0);
    }
    if (impl_->pump_thread.joinable()) {
        impl_->pump_thread.join();
    }
}

bool RootlessCompositor::is_running() const noexcept {
    return impl_->running.load();
}

std::string RootlessCompositor::gpu_adapter_name() const {
    return impl_->adapter_name;
}

bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title) {
    if (!impl_->running.load() || !impl_->control_hwnd) return false;
    auto* payload = new CreateUpdatePayload{desc, title};
    return PostMessageW(impl_->control_hwnd, WM_WSM_CREATE_OR_UPDATE, 0, reinterpret_cast<LPARAM>(payload)) != 0;
}

bool RootlessCompositor::destroy_window(uint64_t window_id) {
    if (!impl_->running.load() || !impl_->control_hwnd) return false;
    return PostMessageW(impl_->control_hwnd, WM_WSM_DESTROY, static_cast<WPARAM>(window_id), 0) != 0;
}

bool RootlessCompositor::present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                                            uint32_t stride, const uint8_t* bgra_pixels,
                                            uint32_t dirty_x, uint32_t dirty_y,
                                            uint32_t dirty_w, uint32_t dirty_h) {
    if (!bgra_pixels || width == 0 || height == 0) return false;
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end()) return false;
    auto& entry = *it->second;

    if (!impl_->ensure_swapchain(entry, width, height)) return false;

    ComPtr<ID3D11Texture2D> backbuffer;
    if (FAILED(entry.swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;

    bool partial = (dirty_w > 0 && dirty_h > 0 &&
                    dirty_x + dirty_w <= width && dirty_y + dirty_h <= height &&
                    entry.frames_presented > 0);

    const bool sizing = impl_->resizing(entry);
    if (sizing) {
        // The fill preview's colour: the frame's bottom row, in the middle (the window's own background).
        const uint8_t* p = bgra_pixels + static_cast<size_t>(height - 1) * stride + static_cast<size_t>(width / 2) * 4u;
        if (!partial || dirty_y + dirty_h >= height) {
            uint32_t c; std::memcpy(&c, p, 4);
            entry.fill_rgba = c | 0xff000000u;
        }
    }

    // Keep a CPU copy of the frame for the taskbar / Alt+Tab thumbnails (not while resizing: one full copy
    // less per frame; the thumbnail is taken again from the first frame after).
    if (sizing) { entry.shadow_w = entry.shadow_h = 0; }
    else if (!entry.menu && impl_->iconic_enabled.load()) {
        const bool resized = entry.shadow_w != width || entry.shadow_h != height;
        if (resized) { entry.shadow.assign(static_cast<size_t>(width) * height * 4, 0); entry.shadow_w = width; entry.shadow_h = height; }
        if (partial && !resized) {
            for (uint32_t row = dirty_y; row < dirty_y + dirty_h; ++row)
                memcpy(&entry.shadow[(static_cast<size_t>(row) * width + dirty_x) * 4], bgra_pixels + static_cast<size_t>(row) * stride + static_cast<size_t>(dirty_x) * 4u, static_cast<size_t>(dirty_w) * 4u);
        } else {
            for (uint32_t row = 0; row < height; ++row)
                memcpy(&entry.shadow[static_cast<size_t>(row) * width * 4], bgra_pixels + static_cast<size_t>(row) * stride, static_cast<size_t>(width) * 4u);
        }
        const int64_t now = steady_ms();
        if (entry.iconic_seen && now - entry.iconic_invalidated_ms > 1000 && impl_->control_hwnd) {
            entry.iconic_invalidated_ms = now;
            PostMessageW(impl_->control_hwnd, WM_WSM_ICONIC, static_cast<WPARAM>(window_id), 0);
        }
    }

    // Native device pixels: draw the frame with the bicubic pass instead of letting DComp bilinear-scale it.
    // Not while resizing: DComp scales the swap chain then, and the upload would be a second full copy.
    if (sizing && impl_->native_resample.load()) entry.native_stale = true;
    else if (impl_->native_resample.load() && !entry.menu && impl_->init_native() &&
        impl_->upload_native_source(entry, width, height, stride, bgra_pixels, dirty_x, dirty_y, dirty_w, dirty_h,
                                    partial && !std::exchange(entry.native_stale, false))) {
        RECT client{}; GetClientRect(entry.hwnd, &client);
        const auto view = impl_->frame_view(entry, client.right, client.bottom);
        if (impl_->wants_native(entry, view)) {
            const bool same = entry.native_shown && entry.native_sc && entry.native_w == static_cast<uint32_t>(std::lround(view.width)) &&
                              entry.native_h == static_cast<uint32_t>(std::lround(view.height));
            if (same ? impl_->render_native(entry) : (impl_->layout(entry), entry.native_shown)) { entry.frames_presented++; return true; }
        }
    }

    if (partial) {
        D3D11_BOX box{dirty_x, dirty_y, 0, dirty_x + dirty_w, dirty_y + dirty_h, 1};
        const uint8_t* src = bgra_pixels + static_cast<size_t>(dirty_y) * stride + static_cast<size_t>(dirty_x) * 4u;
        impl_->d3d_context->UpdateSubresource(backbuffer.Get(), 0, &box, src, stride, 0);

        RECT dirty_rect{
            static_cast<LONG>(dirty_x), static_cast<LONG>(dirty_y),
            static_cast<LONG>(dirty_x + dirty_w), static_cast<LONG>(dirty_y + dirty_h)
        };
        DXGI_PRESENT_PARAMETERS params{};
        params.DirtyRectsCount = 1;
        params.pDirtyRects = &dirty_rect;
        HRESULT hr = entry.swap_chain->Present1(0, 0, &params);
        if (SUCCEEDED(hr)) {
            entry.frames_presented++;
            return true;
        }
        return false;
    }

    D3D11_BOX box{0, 0, 0, width, height, 1};
    impl_->d3d_context->UpdateSubresource(backbuffer.Get(), 0, &box, bgra_pixels, stride, 0);
    HRESULT hr = entry.swap_chain->Present(0, 0);
    if (SUCCEEDED(hr)) {
        entry.frames_presented++;
        return true;
    }
    return false;
}

RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t width, uint32_t height,
                                                                      uint32_t frame_count,
                                                                      bool dirty_rect_only) {
    PerfMetrics m{};
    if (!impl_->running.load() || frame_count == 0) return m;

    const uint64_t bench_wid = 88888;
    proto::WindowDescriptor desc{};
    desc.window_id = bench_wid;
    desc.pid = GetCurrentProcessId();
    desc.bounds = {40, 40, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    desc.visible = 1;
    create_or_update_window(desc, "WSM DirectComposition Benchmark");
    Sleep(150);

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0xCC);
    std::vector<double> samples_us;
    samples_us.reserve(frame_count);

    // Warmup frame
    present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());

    auto t_start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frame_count; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        if (dirty_rect_only) {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data(), 64, 64, 128, 64);
        } else {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());
        }
        auto t1 = std::chrono::steady_clock::now();
        samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    auto t_end = std::chrono::steady_clock::now();

    destroy_window(bench_wid);
    Sleep(50);

    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) sum += v;
    double total_sec = std::chrono::duration<double>(t_end - t_start).count();

    m.frames = samples_us.size();
    m.avg_us = sum / static_cast<double>(samples_us.size());
    m.p50_us = samples_us[samples_us.size() / 2];
    m.p99_us = samples_us[(samples_us.size() * 99) / 100];
    m.fps = total_sec > 0.0 ? static_cast<double>(m.frames) / total_sec : 0.0;
    return m;
}

void RootlessCompositor::set_window_badge(uint64_t window_id, const std::string& text, const std::string& description) {
    if (!impl_->control_hwnd) return;
    auto* p = new BadgePayload{window_id, utf8_to_wide(text), utf8_to_wide(description)};
    if (!PostMessageW(impl_->control_hwnd, WM_WSM_BADGE, 0, reinterpret_cast<LPARAM>(p))) delete p;
}

void RootlessCompositor::set_window_lights(uint64_t window_id, const lights::Lights& l) {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end() || it->second->lights == l) return;
    it->second->lights = l;
    if (!l.valid) it->second->lights_hover = false;
    impl_->update_lights(*it->second);
    if (impl_->dcomp_device) impl_->dcomp_device->Commit();
}

void RootlessCompositor::set_window_progress(uint64_t window_id, int state, int permille) {
    if (!impl_->control_hwnd) return;
    state = state == 1 || state == 2 ? state : 0;
    permille = state == 2 ? std::clamp(permille, 0, 1000) : 0;
    PostMessageW(impl_->control_hwnd, WM_WSM_PROGRESS, static_cast<WPARAM>(window_id), static_cast<LPARAM>((state << 16) | permille));
}

bool RootlessCompositor::set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                                             const std::string& icon_path, const std::string& relaunch_command,
                                             const std::string& display_name) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
        auto it = impl_->windows.find(window_id);
        if (it == impl_->windows.end()) return false;
        hwnd = it->second->hwnd;
    }
    if (!hwnd) return false;
    if (!app_user_model_id.empty()) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IPropertyStore* props = nullptr;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&props)))) {
            PROPVARIANT pv;
            // The relaunch properties go first, all three together, then the ID they belong to.
            // Without the app's own icon the relaunch command's program (wsmlaunch.exe, WSM's icon) stands
            // in: a window with no relaunch command pins wsmd.exe itself to the taskbar (#202).
            std::string relaunch_icon = icon_path.empty() ? std::string() : icon_path + ",0";
            if (relaunch_icon.empty() && relaunch_command.size() > 2 && relaunch_command[0] == '"') {
                const size_t end = relaunch_command.find('"', 1);
                if (end != std::string::npos) relaunch_icon = relaunch_command.substr(1, end - 1) + ",0";
            }
            if (!relaunch_command.empty() && !display_name.empty() && !relaunch_icon.empty()) {
                auto set = [&](const PROPERTYKEY& key, const std::string& value) {
                    PROPVARIANT v;
                    std::wstring w = utf8_to_wide(value);
                    if (SUCCEEDED(InitPropVariantFromString(w.c_str(), &v))) {
                        props->SetValue(key, v);
                        PropVariantClear(&v);
                    }
                };
                set(PKEY_AppUserModel_RelaunchCommand, relaunch_command);
                set(PKEY_AppUserModel_RelaunchDisplayNameResource, display_name);
                set(PKEY_AppUserModel_RelaunchIconResource, relaunch_icon);
            }
            std::wstring id = utf8_to_wide(app_user_model_id);
            if (SUCCEEDED(InitPropVariantFromString(id.c_str(), &pv))) {
                props->SetValue(PKEY_AppUserModel_ID, pv);
                PropVariantClear(&pv);
            }
            props->Release();
        }
    }
    if (!icon_path.empty()) {
        std::wstring ip = utf8_to_wide(icon_path);
        // Sizes for this window's monitor DPI (32/16 at 100%, 48/24 at 150%, 64/32 at 200%): the
        // multi-resolution .ico has a hand-downscaled entry for each, so Windows never rescales.
        const UINT dpi = std::max<UINT>(GetDpiForWindow(hwnd), 96);
        const int big_px = GetSystemMetricsForDpi(SM_CXICON, dpi), small_px = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        auto load = [&](int px) {
            return static_cast<HICON>(LoadImageW(nullptr, ip.c_str(), IMAGE_ICON, px, px, LR_LOADFROMFILE | LR_SHARED));
        };
        if (HICON big = load(big_px)) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
        if (HICON little = load(small_px)) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(little));
    }
    return true;
}

std::vector<WindowSummary> RootlessCompositor::list_windows() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    std::vector<WindowSummary> out;
    out.reserve(impl_->windows.size());
    for (const auto& [id, e] : impl_->windows) {
        WindowSummary s{};
        s.window_id = e->window_id;
        s.pid = e->pid;
        s.title = e->title;
        s.x = e->bounds.x;
        s.y = e->bounds.y;
        s.width = e->bounds.width;
        s.height = e->bounds.height;
        s.visible = e->visible;
        s.focused = e->focused;
        s.frames_presented = e->frames_presented;
        out.push_back(std::move(s));
    }
    return out;
}

} // namespace wsm::compositor
