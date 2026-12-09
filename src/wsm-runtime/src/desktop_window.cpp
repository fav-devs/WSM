#include "wsm/desktop_window.hpp"

#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace wsm::runtime {

namespace {

constexpr UINT WM_DT_RENDER   = WM_APP + 1;
constexpr UINT WM_DT_COMMAND  = WM_APP + 2;   // wParam: command, lParam: argument
constexpr UINT WM_DT_QUIT     = WM_APP + 3;
constexpr UINT_PTR kIndicatorTimer = 1;

enum Command : WPARAM { CmdScale = 1, CmdFullscreen = 2, CmdCapture = 3 };

const char kShaderSource[] = R"HLSL(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 ps_main(VSOut i) : SV_Target { return float4(tex.Sample(smp, i.uv).rgb, 1); }   // BGRX: ignore the X byte
)HLSL";

std::string utf8_from_wide(const wchar_t* w, int n) {
    char buf[16];
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, n, buf, sizeof(buf), nullptr, nullptr);
    return len > 0 ? std::string(buf, static_cast<size_t>(len)) : std::string();
}

struct MonitorList {
    std::vector<HMONITOR> monitors;
    static BOOL CALLBACK enum_proc(HMONITOR m, HDC, LPRECT, LPARAM lp) {
        reinterpret_cast<MonitorList*>(lp)->monitors.push_back(m);
        return TRUE;
    }
};

} // namespace

struct DesktopWindow::Impl {
    Callbacks cb;
    Options opt;

    // Thread and window
    std::thread thread;
    std::mutex ready_mu;
    std::condition_variable ready_cv;
    bool ready = false, failed = false;
    std::string error;
    HWND hwnd = nullptr;
    HWND indicator = nullptr;
    std::atomic<bool> open{false};
    DWORD thread_id = 0;

    // State touched from the window thread (and info())
    mutable std::mutex mu;              // guards D3D objects, source size, flags below
    desktop::ScaleMode scale = desktop::ScaleMode::Fit;
    bool fullscreen = true;
    bool captured = true;
    bool focused = false;
    int monitor_index = -1;
    int client_w = 0, client_h = 0;
    int src_w = 0, src_h = 0;
    uint64_t frames = 0, uploads = 0;
    bool need_render = false;
    std::atomic<bool> render_posted{false};
    RECT restored_rect{};
    LONG restored_style = 0;
    std::string adapter;

    // D3D
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> linear, point;

    // Snapshot request (tests)
    std::mutex snap_mu;
    std::condition_variable snap_cv;
    bool snap_wanted = false, snap_done = false, snap_ok = false;
    std::vector<uint8_t> snap_px;
    int snap_w = 0, snap_h = 0;

    // Input (window thread only)
    int last_ax = -1, last_ay = -1;
    unsigned buttons_down = 0;
    bool packet_pending = false;
    wchar_t high_surrogate = 0;
    bool key_down[256] = {};
    HHOOK hook = nullptr;
    bool swallowed[256] = {};          // keys whose down was swallowed by the hook: swallow the up too

    static Impl*& hook_owner() { static Impl* p = nullptr; return p; }

    // ------------------------------------------------------------------ D3D
    bool create_device(std::string& err) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 3, D3D11_SDK_VERSION,
                                       &device, &got, &context);
        adapter = "GPU";
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, 3, D3D11_SDK_VERSION, &device, &got, &context);
            adapter = "WARP";
        }
        if (FAILED(hr)) { err = "Direct3D 11 device creation failed"; return false; }
        if (adapter == "GPU") {
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<IDXGIAdapter> ad;
            if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&ad))) {
                DXGI_ADAPTER_DESC d{};
                ad->GetDesc(&d);
                char name[256]{};
                WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
                adapter = name;
            }
        }
        ComPtr<ID3DBlob> vsb, psb, errb;
        if (FAILED(D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr, nullptr, nullptr, "vs_main", "vs_4_0", 0, 0, &vsb, &errb)) ||
            FAILED(D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr, nullptr, nullptr, "ps_main", "ps_4_0", 0, 0, &psb, &errb))) {
            err = "shader compilation failed";
            return false;
        }
        device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &this->ps);
        D3D11_SAMPLER_DESC sd{};
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        device->CreateSamplerState(&sd, &linear);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        device->CreateSamplerState(&sd, &point);
        return true;
    }

    bool create_swapchain(std::string& err) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        client_w = std::max<LONG>(rc.right - rc.left, 1);
        client_h = std::max<LONG>(rc.bottom - rc.top, 1);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&factory)))) {
            err = "DXGI factory unavailable";
            return false;
        }
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = static_cast<UINT>(client_w);
        d.Height = static_cast<UINT>(client_h);
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_NONE;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(factory->CreateSwapChainForHwnd(device.Get(), hwnd, &d, nullptr, nullptr, &swap))) {
            err = "swap chain creation failed";
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        return make_rtv();
    }

    bool make_rtv() {
        rtv.Reset();
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        return SUCCEEDED(device->CreateRenderTargetView(back.Get(), nullptr, &rtv));
    }

    void resize_swapchain() {
        std::lock_guard<std::mutex> lk(mu);
        if (!swap) return;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0 || (w == client_w && h == client_h)) return;
        client_w = w; client_h = h;
        context->OMSetRenderTargets(0, nullptr, nullptr);
        rtv.Reset();
        if (FAILED(swap->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, 0))) return;
        make_rtv();
        need_render = true;
    }

    bool upload(const uint8_t* base, int w, int h, size_t stride, int dx, int dy, int dw, int dh) {
        if (!base || w <= 0 || h <= 0 || dw <= 0 || dh <= 0 || dx < 0 || dy < 0 || dx + dw > w || dy + dh > h) return false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!device) return false;
            if (!tex || w != src_w || h != src_h) {
                if (dx != 0 || dy != 0 || dw != w || dh != h) return false;   // a new size needs the whole frame
                D3D11_TEXTURE2D_DESC td{};
                td.Width = static_cast<UINT>(w); td.Height = static_cast<UINT>(h);
                td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                ComPtr<ID3D11Texture2D> nt;
                if (FAILED(device->CreateTexture2D(&td, nullptr, &nt))) return false;
                ComPtr<ID3D11ShaderResourceView> ns;
                if (FAILED(device->CreateShaderResourceView(nt.Get(), nullptr, &ns))) return false;
                tex = nt; srv = ns; src_w = w; src_h = h;
            }
            D3D11_BOX box{static_cast<UINT>(dx), static_cast<UINT>(dy), 0, static_cast<UINT>(dx + dw), static_cast<UINT>(dy + dh), 1};
            context->UpdateSubresource(tex.Get(), 0, &box, base + static_cast<size_t>(dy) * stride + static_cast<size_t>(dx) * 4, static_cast<UINT>(stride), 0);
            need_render = true;
            ++uploads;
        }
        request_render();
        return true;
    }

    void request_render() {
        if (hwnd && !render_posted.exchange(true)) PostMessageW(hwnd, WM_DT_RENDER, 0, 0);
    }

    void render() {
        render_posted.store(false);
        std::lock_guard<std::mutex> lk(mu);
        if (!swap || !rtv) return;
        if (!need_render && !snap_wanted) return;
        need_render = false;
        const float black[4] = {0, 0, 0, 1};
        ID3D11RenderTargetView* rt = rtv.Get();
        context->OMSetRenderTargets(1, &rt, nullptr);
        context->ClearRenderTargetView(rtv.Get(), black);
        if (tex && src_w > 0) {
            const desktop::Dest d = desktop::compute_dest(client_w, client_h, src_w, src_h, scale);
            D3D11_VIEWPORT vp{d.x, d.y, d.w, d.h, 0.0f, 1.0f};
            context->RSSetViewports(1, &vp);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->IASetInputLayout(nullptr);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11ShaderResourceView* sv = srv.Get();
            context->PSSetShaderResources(0, 1, &sv);
            ID3D11SamplerState* ss = (scale == desktop::ScaleMode::Integer || scale == desktop::ScaleMode::Native) ? point.Get() : linear.Get();
            context->PSSetSamplers(0, 1, &ss);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            context->PSSetShaderResources(0, 1, &none);
        }
        if (snap_wanted) read_back_locked();
        swap->Present(0, 0);
        ++frames;
    }

    void read_back_locked() {
        std::lock_guard<std::mutex> sl(snap_mu);
        snap_ok = false;
        ComPtr<ID3D11Texture2D> back;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            D3D11_TEXTURE2D_DESC td{};
            back->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg;
            if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &stg))) {
                context->CopyResource(stg.Get(), back.Get());
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(context->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    snap_w = static_cast<int>(td.Width); snap_h = static_cast<int>(td.Height);
                    snap_px.resize(static_cast<size_t>(snap_w) * snap_h * 4);
                    for (int y = 0; y < snap_h; ++y)
                        std::memcpy(&snap_px[static_cast<size_t>(y) * snap_w * 4], static_cast<uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(snap_w) * 4);
                    context->Unmap(stg.Get(), 0);
                    snap_ok = true;
                }
            }
        }
        snap_wanted = false;
        snap_done = true;
        snap_cv.notify_all();
    }

    // ------------------------------------------------------------------ window geometry
    HMONITOR pick_monitor() {
        MonitorList list;
        EnumDisplayMonitors(nullptr, nullptr, MonitorList::enum_proc, reinterpret_cast<LPARAM>(&list));
        if (list.monitors.empty()) return MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (opt.monitor >= 0 && opt.monitor < static_cast<int>(list.monitors.size())) {
            monitor_index = opt.monitor;
            return list.monitors[static_cast<size_t>(opt.monitor)];
        }
        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        for (size_t i = 0; i < list.monitors.size(); ++i) if (list.monitors[i] == m) monitor_index = static_cast<int>(i);
        return m;
    }

    void apply_window_mode(bool fs) {
        MONITORINFO mi{sizeof(mi)};
        HMONITOR m = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : pick_monitor();
        GetMonitorInfoW(m, &mi);
        if (fs) {
            if (!fullscreen_applied) { GetWindowRect(hwnd, &restored_rect); restored_style = GetWindowLongW(hwnd, GWL_STYLE); }
            SetWindowLongW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            fullscreen_applied = true;
        } else {
            const LONG style = (fullscreen_applied && restored_style) ? restored_style : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowLongW(hwnd, GWL_STYLE, style | WS_VISIBLE);
            RECT r = restored_rect;
            if (!fullscreen_applied || r.right <= r.left) {
                const int mw = mi.rcWork.right - mi.rcWork.left, mh = mi.rcWork.bottom - mi.rcWork.top;
                const int w = mw * 3 / 4, h = mh * 3 / 4;
                r = {mi.rcWork.left + (mw - w) / 2, mi.rcWork.top + (mh - h) / 2, mi.rcWork.left + (mw - w) / 2 + w, mi.rcWork.top + (mh - h) / 2 + h};
            }
            SetWindowPos(hwnd, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            fullscreen_applied = false;
        }
        { std::lock_guard<std::mutex> lk(mu); fullscreen = fs; }
        resize_swapchain();
    }
    bool fullscreen_applied = false;

    // ------------------------------------------------------------------ indicator
    void show_indicator(const wchar_t* text) {
        if (!opt.show_indicator || !hwnd) return;
        const int w = 460, h = 36;
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const int x = mi.rcMonitor.left + (mi.rcMonitor.right - mi.rcMonitor.left - w) / 2, y = mi.rcMonitor.top + 14;
        if (!indicator) {
            indicator = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                        L"WSM.DesktopMode.Indicator", L"", WS_POPUP, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!indicator) return;
        }
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        // Rounded dark pill with white text; per-pixel alpha is premultiplied.
        auto* px = static_cast<uint32_t*>(bits);
        for (int i = 0; i < w * h; ++i) px[i] = 0xD8202020;                      // ~85 % opaque, premultiplied dark grey
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(255, 255, 255));
        HFONT font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldf = SelectObject(mem, font);
        RECT tr{0, 0, w, h};
        DrawTextW(mem, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(mem, oldf);
        DeleteObject(font);
        for (int i = 0; i < w * h; ++i) px[i] |= 0xFF000000;                       // GDI text leaves alpha 0: make everything opaque
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 235, 0};
        POINT src{0, 0}, pos{x, y};
        SIZE sz{w, h};
        UpdateLayeredWindow(indicator, screen, &pos, &sz, mem, &src, 0, &bf, ULW_ALPHA);
        ShowWindow(indicator, SW_SHOWNA);
        SetWindowPos(indicator, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        SetTimer(hwnd, kIndicatorTimer, 2800, nullptr);
    }

    // ------------------------------------------------------------------ input
    desktop::Dest current_dest() {
        std::lock_guard<std::mutex> lk(mu);
        return desktop::compute_dest(client_w, client_h, src_w > 0 ? src_w : client_w, src_h > 0 ? src_h : client_h, scale);
    }

    void send_text_unit(wchar_t u) {
        wchar_t units[2];
        int n = 0;
        if (u >= 0xD800 && u <= 0xDBFF) { high_surrogate = u; return; }
        if (u >= 0xDC00 && u <= 0xDFFF) {
            if (!high_surrogate) return;
            units[0] = high_surrogate; units[1] = u; n = 2; high_surrogate = 0;
        } else { high_surrogate = 0; units[0] = u; n = 1; }
        const std::string s = utf8_from_wide(units, n);
        if (!s.empty() && cb.on_text) cb.on_text(s);
    }

    void release_all_keys() {
        for (int vk = 0; vk < 256; ++vk)
            if (key_down[vk]) { key_down[vk] = false; if (cb.on_key) cb.on_key(static_cast<uint32_t>(vk), false, false); }
        for (int b = 0; b < 5; ++b)
            if (buttons_down & (1u << b)) { if (cb.on_button) cb.on_button(b, false, std::max(last_ax, 0), std::max(last_ay, 0)); }
        buttons_down = 0;
        std::memset(swallowed, 0, sizeof(swallowed));
    }

    static uint32_t resolve_vk(WPARAM wParam, LPARAM lParam) {
        const bool ext = (lParam & (1 << 24)) != 0;
        switch (wParam) {
            case VK_SHIFT: return MapVirtualKeyW((lParam >> 16) & 0xFF, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? VK_RSHIFT : VK_LSHIFT;
            case VK_CONTROL: return ext ? VK_RCONTROL : VK_LCONTROL;
            case VK_MENU: return ext ? VK_RMENU : VK_LMENU;
            default: return static_cast<uint32_t>(wParam);
        }
    }

    void forward_key(uint32_t vk, bool down, bool repeat) {
        if (vk < 256) {
            if (down) { if (key_down[vk] && !repeat) repeat = true; key_down[vk] = true; }
            else key_down[vk] = false;
        }
        if (cb.on_key) cb.on_key(vk, down, repeat);
    }

    void toggle_capture() {
        bool now;
        { std::lock_guard<std::mutex> lk(mu); captured = !captured; now = captured; }
        show_indicator(now ? L"Keyboard captured by the Mac   (Ctrl+Alt+Win to release)" : L"Keyboard released to Windows   (Ctrl+Alt+Win to capture)");
    }

    static LRESULT CALLBACK ll_hook(int code, WPARAM wParam, LPARAM lParam) {
        Impl* self = hook_owner();
        if (code == HC_ACTION && self && self->hwnd) {
            const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            const bool up = (k->flags & LLKHF_UP) != 0;
            if (!(k->flags & LLKHF_INJECTED) && k->vkCode < 256) {
                const bool is_win = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN;
                const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0, alt = (k->flags & LLKHF_ALTDOWN) != 0;
                if (up && self->swallowed[k->vkCode]) {                       // the matching release of a swallowed press
                    self->swallowed[k->vkCode] = false;
                    if (self->captured) self->forward_key(k->vkCode, false, false);
                    return 1;
                }
                if (!up && is_win && ctrl && alt) {                           // Ctrl+Alt+Win: release / recapture
                    self->swallowed[k->vkCode] = true;
                    self->toggle_capture();
                    return 1;
                }
                bool intercept = false;
                if (self->captured) {
                    intercept = is_win || (alt && (k->vkCode == VK_TAB || k->vkCode == VK_ESCAPE)) || (ctrl && k->vkCode == VK_ESCAPE);
                }
                if (intercept) {
                    if (!up) { self->swallowed[k->vkCode] = true; self->forward_key(k->vkCode, true, false); }
                    else self->forward_key(k->vkCode, false, false);
                    return 1;
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    void install_hook() {
        if (hook || !opt.capture_system_keys) return;
        hook_owner() = this;
        hook = SetWindowsHookExW(WH_KEYBOARD_LL, ll_hook, GetModuleHandleW(nullptr), 0);
    }
    void remove_hook() {
        if (hook) { UnhookWindowsHookEx(hook); hook = nullptr; }
        if (hook_owner() == this) hook_owner() = nullptr;
        std::memset(swallowed, 0, sizeof(swallowed));
    }

    LRESULT handle(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_DT_RENDER: render(); return 0;
            case WM_DT_COMMAND:
                if (wp == CmdScale) { std::lock_guard<std::mutex> lk(mu); scale = static_cast<desktop::ScaleMode>(lp); need_render = true; request_render(); }
                else if (wp == CmdFullscreen) apply_window_mode(lp != 0);
                else if (wp == CmdCapture) { std::lock_guard<std::mutex> lk(mu); captured = lp != 0; }
                return 0;
            case WM_DT_QUIT: DestroyWindow(h); return 0;
            case WM_DESTROY: PostQuitMessage(0); return 0;
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); { std::lock_guard<std::mutex> lk(mu); need_render = true; } render(); return 0; }
            case WM_SIZE: if (wp != SIZE_MINIMIZED) { resize_swapchain(); render(); } return 0;
            case WM_DISPLAYCHANGE: if (fullscreen_applied) apply_window_mode(true); return 0;
            case WM_DPICHANGED: {
                if (!fullscreen_applied) {
                    const RECT* r = reinterpret_cast<const RECT*>(lp);
                    SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
                }
                return 0;
            }
            case WM_TIMER: if (wp == kIndicatorTimer) { KillTimer(h, kIndicatorTimer); if (indicator) ShowWindow(indicator, SW_HIDE); } return 0;
            case WM_SETFOCUS: {
                { std::lock_guard<std::mutex> lk(mu); focused = true; }
                install_hook();
                if (cb.on_focus_gained) cb.on_focus_gained();
                { bool c; { std::lock_guard<std::mutex> lk(mu); c = captured; }
                  show_indicator(c ? L"Keyboard captured by the Mac   (Ctrl+Alt+Win to release)" : L"Keyboard released to Windows   (Ctrl+Alt+Win to capture)"); }
                return 0;
            }
            case WM_KILLFOCUS:
                { std::lock_guard<std::mutex> lk(mu); focused = false; }
                remove_hook();
                release_all_keys();
                if (cb.on_focus_lost) cb.on_focus_lost();
                return 0;
            case WM_CLOSE:
                if (cb.on_closed) cb.on_closed();
                return 0;                     // the owner calls close()
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) { SetCursor(opt.guest_cursor ? nullptr : LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
                break;
            case WM_MOUSEMOVE: {
                const auto d = current_dest();
                const auto p = desktop::map_pointer(d, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (p.ax != last_ax || p.ay != last_ay) { last_ax = p.ax; last_ay = p.ay; if (cb.on_pointer_move) cb.on_pointer_move(p.ax, p.ay); }
                return 0;
            }
            case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
            case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: {
                const bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
                int button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 0 : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 1 :
                             (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) ? 2 : (GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4);
                const auto d = current_dest();
                const auto p = desktop::map_pointer(d, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (down && !p.inside) return (msg == WM_XBUTTONDOWN) ? TRUE : 0;      // a click on a letterbox bar is not for the Mac
                if (down) { if (!buttons_down) SetCapture(h); buttons_down |= 1u << button; }
                else { buttons_down &= ~(1u << button); if (!buttons_down) ReleaseCapture(); }
                if (p.ax != last_ax || p.ay != last_ay) { last_ax = p.ax; last_ay = p.ay; if (cb.on_pointer_move) cb.on_pointer_move(p.ax, p.ay); }
                if (cb.on_button) cb.on_button(button, down, p.ax, p.ay);
                return (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) ? TRUE : 0;
            }
            case WM_MOUSEWHEEL: if (cb.on_wheel) cb.on_wheel(static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA, 0); return 0;
            case WM_MOUSEHWHEEL: if (cb.on_wheel) cb.on_wheel(0, static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA); return 0;
            case WM_CHAR: {
                const bool text = packet_pending;
                packet_pending = false;
                if (text) send_text_unit(static_cast<wchar_t>(wp));
                return 0;
            }
            case WM_SYSCHAR: return 0;
            case WM_IME_CHAR: send_text_unit(static_cast<wchar_t>(wp)); return 0;
            case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: {
                const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
                if (wp == VK_PACKET || wp == VK_PROCESSKEY) {
                    if (wp == VK_PACKET && down) packet_pending = true;
                    return 0;
                }
                if (wp == VK_CONTROL && !(lp & (1 << 24))) {      // AltGr = fake Left Ctrl + Right Alt with one timestamp: drop the Ctrl
                    MSG next{};
                    if (PeekMessageW(&next, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) && next.wParam == VK_MENU && (next.lParam & (1 << 24)) &&
                        next.time == static_cast<DWORD>(GetMessageTime())) return 0;
                }
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                if (down && ctrl && alt && wp == VK_RETURN) { apply_window_mode(!fullscreen_applied); return 0; }   // Ctrl+Alt+Enter: fullscreen <-> window
                if (msg == WM_SYSKEYDOWN && wp == VK_F4 && alt && !ctrl) return DefWindowProcW(h, msg, wp, lp);       // Alt+F4 closes the window
                const uint32_t vk = resolve_vk(wp, lp);
                forward_key(vk, down, down && (lp & (1 << 30)) != 0);
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        return self->handle(h, msg, wp, lp);
    }

    void signal_ready(bool ok, const std::string& err) {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready = true; failed = !ok; error = err;
        ready_cv.notify_all();
    }

    void thread_main() {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);   // no-op when already set
        WNDCLASSW wc{};
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WSM.DesktopMode";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        WNDCLASSW ic{};
        ic.lpfnWndProc = DefWindowProcW;
        ic.hInstance = wc.hInstance;
        ic.lpszClassName = L"WSM.DesktopMode.Indicator";
        RegisterClassW(&ic);

        HMONITOR mon = pick_monitor();
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);
        const DWORD style = opt.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;
        int x = mi.rcMonitor.left, y = mi.rcMonitor.top, w = mi.rcMonitor.right - mi.rcMonitor.left, h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        if (!opt.fullscreen) {
            const int mw = mi.rcWork.right - mi.rcWork.left, mh = mi.rcWork.bottom - mi.rcWork.top;
            w = mw * 3 / 4; h = mh * 3 / 4;
            x = mi.rcWork.left + (mw - w) / 2; y = mi.rcWork.top + (mh - h) / 2;
        }
        hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, opt.title.c_str(), style, x, y, w, h, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) { signal_ready(false, "could not create the window"); return; }
        thread_id = GetCurrentThreadId();
        fullscreen_applied = opt.fullscreen;
        std::string err;
        if (!create_device(err) || !create_swapchain(err)) { DestroyWindow(hwnd); hwnd = nullptr; signal_ready(false, err); return; }
        { std::lock_guard<std::mutex> lk(mu); fullscreen = opt.fullscreen; scale = opt.scale; captured = opt.capture_system_keys; monitor_index = monitor_index; }
        open.store(true);
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        signal_ready(true, {});

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        open.store(false);
        remove_hook();
        if (indicator) { DestroyWindow(indicator); indicator = nullptr; }
        {
            std::lock_guard<std::mutex> lk(mu);
            if (context) context->ClearState();
            rtv.Reset(); srv.Reset(); tex.Reset(); swap.Reset(); linear.Reset(); point.Reset(); vs.Reset(); ps.Reset();
            context.Reset(); device.Reset();
            src_w = src_h = 0;
        }
        hwnd = nullptr;
    }
};

DesktopWindow::DesktopWindow(Callbacks callbacks) : impl_(new Impl) { impl_->cb = std::move(callbacks); }
DesktopWindow::~DesktopWindow() { close(); }

bool DesktopWindow::open(const Options& options, std::string& err) {
    if (impl_->open.load()) { err = "already open"; return false; }
    if (impl_->thread.joinable()) impl_->thread.join();
    impl_->opt = options;
    impl_->ready = false; impl_->failed = false; impl_->error.clear();
    impl_->thread = std::thread([this] { impl_->thread_main(); });
    std::unique_lock<std::mutex> lk(impl_->ready_mu);
    impl_->ready_cv.wait(lk, [this] { return impl_->ready; });
    if (impl_->failed) {
        err = impl_->error;
        lk.unlock();
        if (impl_->thread.joinable()) impl_->thread.join();
        return false;
    }
    return true;
}

void DesktopWindow::close() {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_QUIT, 0, 0);
    if (impl_->thread.joinable() && impl_->thread.get_id() != std::this_thread::get_id()) impl_->thread.join();
}

bool DesktopWindow::is_open() const { return impl_->open.load(); }

bool DesktopWindow::upload(const uint8_t* base, int w, int h, size_t stride, int dx, int dy, int dw, int dh) {
    return impl_->open.load() && impl_->upload(base, w, h, stride, dx, dy, dw, dh);
}

void DesktopWindow::set_scale(desktop::ScaleMode mode) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdScale, static_cast<LPARAM>(mode));
}
void DesktopWindow::set_fullscreen(bool on) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdFullscreen, on ? 1 : 0);
}
void DesktopWindow::set_capture_system_keys(bool on) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdCapture, on ? 1 : 0);
}

DesktopWindow::Info DesktopWindow::info() const {
    Info i;
    std::lock_guard<std::mutex> lk(impl_->mu);
    i.open = impl_->open.load();
    i.fullscreen = impl_->fullscreen; i.keys_captured = impl_->captured; i.focused = impl_->focused;
    i.monitor = impl_->monitor_index; i.client_w = impl_->client_w; i.client_h = impl_->client_h;
    i.source_w = impl_->src_w; i.source_h = impl_->src_h; i.scale = impl_->scale;
    i.frames_rendered = impl_->frames; i.uploads = impl_->uploads; i.adapter = impl_->adapter;
    return i;
}

bool DesktopWindow::snapshot(std::vector<uint8_t>& bgra, int& w, int& h) {
    if (!impl_->open.load()) return false;
    {
        std::lock_guard<std::mutex> sl(impl_->snap_mu);
        impl_->snap_wanted = true; impl_->snap_done = false; impl_->snap_ok = false;
    }
    { std::lock_guard<std::mutex> lk(impl_->mu); impl_->need_render = true; }
    impl_->request_render();
    std::unique_lock<std::mutex> sl(impl_->snap_mu);
    if (!impl_->snap_cv.wait_for(sl, std::chrono::seconds(5), [this] { return impl_->snap_done; })) return false;
    if (!impl_->snap_ok) return false;
    bgra = impl_->snap_px; w = impl_->snap_w; h = impl_->snap_h;
    return true;
}

int DesktopWindow::monitor_count() {
    MonitorList list;
    EnumDisplayMonitors(nullptr, nullptr, MonitorList::enum_proc, reinterpret_cast<LPARAM>(&list));
    return static_cast<int>(list.monitors.size());
}

} // namespace wsm::runtime
