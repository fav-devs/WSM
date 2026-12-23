#include "wsm/desktop_window.hpp"
#include "wsm/ime_keys.hpp"

#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>   // IDXGIFactory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING
#include <wrl/client.h>
#include <wincodec.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;

namespace wsm::runtime {

namespace {

constexpr UINT WM_DT_RENDER   = WM_APP + 1;
constexpr UINT WM_DT_COMMAND  = WM_APP + 2;   // wParam: command, lParam: argument
constexpr UINT WM_DT_QUIT     = WM_APP + 3;
constexpr UINT_PTR kIndicatorTimer = 1;
constexpr UINT_PTR kToolbarTick = 2;       // 100 ms while fullscreen: top-edge dwell, auto-hide
constexpr UINT_PTR kToolbarFade = 3;       // ~16 ms while the bar fades
constexpr UINT_PTR kEscHold = 4;           // holding Esc leaves full screen
constexpr int kEscHoldMs = 1500;

enum Command : WPARAM { CmdScale = 1, CmdFullscreen = 2, CmdCapture = 3, CmdFilter = 4, CmdSharpen = 5, CmdMonitor = 6, CmdToolbar = 7 };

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

// High-quality resampler (shader model 5): separable Catmull-Rom (bicubic, 4x4) or Lanczos-3 (6x6) computed from
// exact texel fetches, plus an optional unsharp mask. Runs in the texture's own (sRGB-encoded) space on purpose:
// the framebuffer is sRGB, the swap chain is B8G8R8A8_UNORM, so nothing is converted and 1:1 stays bit-exact.
const char kHqShaderSource[] = R"HLSL(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
cbuffer P : register(b0) { float4 p0; float4 p1; };    // p0 = (src_w, src_h, mode 2=bicubic 3=lanczos, sharpen)   p1 = (uv per dest px x, y, 0, 0)
Texture2D tex : register(t0);
SamplerState lin : register(s0);
float wcr(float x) { x = abs(x); return x < 1 ? (1.5 * x - 2.5) * x * x + 1 : (x < 2 ? ((-0.5 * x + 2.5) * x - 4) * x + 2 : 0); }
float sinc_(float x) { x *= 3.14159265; return abs(x) < 1e-5 ? 1 : sin(x) / x; }
float wlz(float x) { x = abs(x); return x < 3 ? sinc_(x) * sinc_(x / 3) : 0; }
float3 fetch(int2 c) { return tex.Load(int3(clamp(c, int2(0, 0), int2(p0.xy) - 1), 0)).rgb; }
float3 resample(float2 uv) {
    float2 pos = uv * p0.xy - 0.5;
    float2 fl = floor(pos), fr = pos - fl;
    const bool lz = p0.z > 2.5;
    const int R = lz ? 3 : 2;
    float wx[6], wy[6];
    float sx = 0, sy = 0;
    [unroll] for (int k = 0; k < 6; ++k) {
        const float d = float(k) - float(R - 1);                  // tap offsets 1-R .. R
        wx[k] = k < 2 * R ? (lz ? wlz(fr.x - d) : wcr(fr.x - d)) : 0;
        wy[k] = k < 2 * R ? (lz ? wlz(fr.y - d) : wcr(fr.y - d)) : 0;
        sx += wx[k]; sy += wy[k];
    }
    float3 acc = 0;
    int2 base = int2(fl) - (R - 1);
    [loop] for (int j = 0; j < 2 * R; ++j) {
        float3 row = 0;
        [loop] for (int i = 0; i < 2 * R; ++i) row += fetch(base + int2(i, j)) * wx[i];
        acc += row * wy[j];
    }
    return acc / (sx * sy);
}
float4 ps_main(VSOut i) : SV_Target {
    float3 c = resample(i.uv);
    if (p0.w > 0) {                                              // unsharp mask, radius = one destination pixel
        float3 b = 0.25 * (tex.Sample(lin, i.uv + float2(p1.x, 0)).rgb + tex.Sample(lin, i.uv - float2(p1.x, 0)).rgb +
                           tex.Sample(lin, i.uv + float2(0, p1.y)).rgb + tex.Sample(lin, i.uv - float2(0, p1.y)).rgb);
        c += p0.w * 1.5 * (c - b);
    }
    return float4(saturate(c), 1);
}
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
    HWND toolbar = nullptr;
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
    desktop::Filter filter = desktop::Filter::Auto, filter_used = desktop::Filter::Bilinear;
    float sharpen = 0.0f;
    int dest_w = 0, dest_h = 0;
    bool span = false;
    bool hq_ok = false;
    bool entry_hint_pending = false;
    // Mac-Mode present path (window thread; published via info() under mu)
    bool tearing_supported = false;    // adapter reports DXGI_FEATURE_PRESENT_ALLOW_TEARING
    bool tearing = false;              // swap chain was created with the tearing flag
    bool frame_stats_ok = false;       // last GetFrameStatistics succeeded (a real flip/independent path)
    UINT swap_flags = 0;               // flags the swap chain was created with (kept for ResizeBuffers)
    UINT present_flags = 0;            // extra flags for Present() (DXGI_PRESENT_ALLOW_TEARING or 0)
    std::string present_mode_str;
    // Toolbar (window thread only except where noted)
    desktop::ToolbarVisibility tbv;
    desktop::ToolbarLayout tbl;
    int tb_hover = -1, tb_focus = -1, tb_alpha = 0, tb_target = 0, tb_x = 0, tb_y = 0, tb_ui = 100;
    bool tb_visible_pub = false;       // guarded by mu (for info())
    bool tb_swallowed[256] = {};
    bool tb_tracking = false;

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
    ComPtr<ID3D11PixelShader> ps_hq;
    ComPtr<ID3D11Buffer> cbuf;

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
        if (got >= D3D_FEATURE_LEVEL_11_0) {                       // bicubic / Lanczos need shader model 5; older GPUs stay on bilinear
            ComPtr<ID3DBlob> hqb, hqe;
            if (SUCCEEDED(D3DCompile(kHqShaderSource, sizeof(kHqShaderSource) - 1, nullptr, nullptr, nullptr, "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &hqb, &hqe)) &&
                SUCCEEDED(device->CreatePixelShader(hqb->GetBufferPointer(), hqb->GetBufferSize(), nullptr, &ps_hq))) {
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                hq_ok = SUCCEEDED(device->CreateBuffer(&bd, nullptr, &cbuf));
            } else if (hqe && cb.on_log) cb.on_log(std::string("HQ shader: ") + static_cast<const char*>(hqe->GetBufferPointer()));
        }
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
        // Mac Mode: ask for tearing so DWM can promote this to a hardware independent flip (no composition).
        // Only when the adapter supports it and we are borderless-fullscreen (tearing is invalid windowed).
        tearing_supported = false;
        if (opt.exclusive) {
            ComPtr<IDXGIFactory5> f5;
            BOOL allow = FALSE;
            if (SUCCEEDED(factory.As(&f5)) &&
                SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
                tearing_supported = allow != FALSE;
        }
        const desktop::PresentPlan pp = desktop::plan_present(opt.exclusive, tearing_supported, opt.fullscreen, true);
        tearing = pp.allow_tearing;
        swap_flags = pp.allow_tearing ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
        present_flags = pp.allow_tearing ? static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING) : 0u;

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
        d.Flags = swap_flags;
        if (FAILED(factory->CreateSwapChainForHwnd(device.Get(), hwnd, &d, nullptr, nullptr, &swap))) {
            // Fall back without the tearing flag (e.g. a driver that lied about support).
            if (swap_flags) {
                d.Flags = 0; swap_flags = 0; present_flags = 0; tearing = false;
                if (FAILED(factory->CreateSwapChainForHwnd(device.Get(), hwnd, &d, nullptr, nullptr, &swap))) { err = "swap chain creation failed"; return false; }
            } else { err = "swap chain creation failed"; return false; }
        }
        present_mode_str = desktop::present_mode_label(opt.exclusive, true, tearing, opt.fullscreen, true);
        // No DXGI_MWA_NO_ALT_ENTER override needed; Alt+Enter is already swallowed. Block the Alt+Enter->exclusive
        // transition DXGI would otherwise do, and keep it from touching the window on mode changes.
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
        if (FAILED(swap->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, swap_flags))) return;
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
            desktop::Filter fu = desktop::resolve_filter(filter, d, src_w, src_h);
            // Fill/Native crop and Native/Integer are 1:1 or whole-number by construction; nearest there is lossless.
            if (!hq_ok && (fu == desktop::Filter::Bicubic || fu == desktop::Filter::Lanczos)) fu = desktop::Filter::Bilinear;
            filter_used = fu; dest_w = static_cast<int>(d.w); dest_h = static_cast<int>(d.h);
            D3D11_VIEWPORT vp{d.x, d.y, d.w, d.h, 0.0f, 1.0f};
            context->RSSetViewports(1, &vp);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->IASetInputLayout(nullptr);
            context->VSSetShader(vs.Get(), nullptr, 0);
            const bool hq = fu == desktop::Filter::Bicubic || fu == desktop::Filter::Lanczos;
            if (hq) {
                const float cbv[8] = {static_cast<float>(src_w), static_cast<float>(src_h), fu == desktop::Filter::Lanczos ? 3.0f : 2.0f, sharpen,
                                      d.w > 0 ? 1.0f / d.w : 0.0f, d.h > 0 ? 1.0f / d.h : 0.0f, 0.0f, 0.0f};
                context->UpdateSubresource(cbuf.Get(), 0, nullptr, cbv, 0, 0);
                ID3D11Buffer* cb0 = cbuf.Get();
                context->PSSetConstantBuffers(0, 1, &cb0);
                context->PSSetShader(ps_hq.Get(), nullptr, 0);
            } else context->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11ShaderResourceView* sv = srv.Get();
            context->PSSetShaderResources(0, 1, &sv);
            ID3D11SamplerState* ss = fu == desktop::Filter::Nearest ? point.Get() : linear.Get();
            context->PSSetSamplers(0, 1, &ss);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            context->PSSetShaderResources(0, 1, &none);
        }
        if (snap_wanted) read_back_locked();
        swap->Present(0, present_flags);
        ++frames;
        // Frame statistics only come back on a real flip/independent path; a good in-app signal Mac Mode took.
        if (opt.exclusive) {
            DXGI_FRAME_STATISTICS fs{};
            frame_stats_ok = SUCCEEDED(swap->GetFrameStatistics(&fs));
        }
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
    struct Mon { HMONITOR h; RECT r; };
    static std::vector<Mon> monitors() {
        std::vector<Mon> out;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(m, &mi)) reinterpret_cast<std::vector<Mon>*>(lp)->push_back({m, mi.rcMonitor});
            return TRUE;
        }, reinterpret_cast<LPARAM>(&out));
        return out;
    }

    HMONITOR pick_monitor() {
        const auto mons = monitors();
        if (mons.empty()) return MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (opt.monitor >= 0 && opt.monitor < static_cast<int>(mons.size())) {
            monitor_index = opt.monitor;
            return mons[static_cast<size_t>(opt.monitor)].h;
        }
        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        for (size_t i = 0; i < mons.size(); ++i) if (mons[i].h == m) monitor_index = static_cast<int>(i);
        return m;
    }

    // Rectangle of the fullscreen window: one monitor, or the bounding box of the span set (all monitors when empty).
    RECT fullscreen_rect() {
        const auto mons = monitors();
        if (span && !mons.empty()) {
            std::vector<desktop::Rect> rs;
            for (size_t i = 0; i < mons.size(); ++i) {
                const bool in = opt.span_monitors.empty() ||
                                std::find(opt.span_monitors.begin(), opt.span_monitors.end(), static_cast<int>(i)) != opt.span_monitors.end();
                if (in) rs.push_back({mons[i].r.left, mons[i].r.top, mons[i].r.right - mons[i].r.left, mons[i].r.bottom - mons[i].r.top});
            }
            if (rs.empty()) for (const auto& m : mons) rs.push_back({m.r.left, m.r.top, m.r.right - m.r.left, m.r.bottom - m.r.top});
            const auto u = desktop::union_rect(rs);
            return {u.x, u.y, u.x + u.w, u.y + u.h};
        }
        if (monitor_index >= 0 && monitor_index < static_cast<int>(mons.size())) return mons[static_cast<size_t>(monitor_index)].r;
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : pick_monitor(), &mi);
        return mi.rcMonitor;
    }

    void place_fullscreen() {
        const RECT r = fullscreen_rect();
        SetWindowLongW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        for (int i = 0; i < 2; ++i)         // twice: the first move may be adjusted by a DPI change between monitors
            SetWindowPos(hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        fullscreen_applied = true;
    }

    void apply_window_mode(bool fs) {
        MONITORINFO mi{sizeof(mi)};
        HMONITOR m = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : pick_monitor();
        GetMonitorInfoW(m, &mi);
        if (fs) {
            if (!fullscreen_applied) {
                GetWindowRect(hwnd, &restored_rect); restored_style = GetWindowLongW(hwnd, GWL_STYLE);
                const auto mons = monitors();                      // fullscreen on the monitor the window is on
                for (size_t i = 0; i < mons.size(); ++i) if (mons[i].h == m) { monitor_index = static_cast<int>(i); { std::lock_guard<std::mutex> lk(mu); } }
                entry_hint_pending = true;
            }
            place_fullscreen();
        } else {
            tb_hide(true);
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
            span = false;
        }
        { std::lock_guard<std::mutex> lk(mu); fullscreen = fs; }
        resize_swapchain();
        update_toolbar_timer();
        if (fs && entry_hint_pending) { entry_hint_pending = false; show_entry_hint(); }
    }
    bool fullscreen_applied = false;

    // index >= 0: that monitor; -2: span (the span set, else all). Fullscreen only: a windowed window goes fullscreen there.
    void move_to_monitor(int idx) {
        const auto mons = monitors();
        if (idx == -2) { span = mons.size() > 1; }
        else if (idx >= 0 && idx < static_cast<int>(mons.size())) { span = false; monitor_index = idx; }
        else return;
        { std::lock_guard<std::mutex> lk(mu); if (!span) monitor_index = monitor_index; }
        if (!fullscreen_applied) { GetWindowRect(hwnd, &restored_rect); restored_style = GetWindowLongW(hwnd, GWL_STYLE); }
        place_fullscreen();
        { std::lock_guard<std::mutex> lk(mu); fullscreen = true; }
        resize_swapchain();
        update_toolbar_timer();
        tb_position();
        show_indicator(span ? L"Spanning all monitors" : (L"Display " + std::to_wstring(monitor_index + 1)).c_str(), 1800);
    }
    int monitor_cycle_next() {          // 0..n-1 then span (-2) when there is more than one monitor, then 0 ...
        const int n = static_cast<int>(monitors().size());
        if (span) return 0;
        if (monitor_index + 1 < n) return monitor_index + 1;
        return n > 1 ? -2 : 0;
    }

    // ------------------------------------------------------------------ indicator
    int ui_pct() const { return hwnd ? static_cast<int>(GetDpiForWindow(hwnd)) * 100 / 96 : 100; }

    void show_entry_hint() {
        show_indicator(L"The Windows key goes to the Mac  \u2022  Ctrl+Alt+Win: release the keyboard  \u2022  Hold Esc or Ctrl+Alt+Enter: leave full screen  \u2022  Ctrl+Alt+F10: toolbar", 7000);
    }

    void show_indicator(const wchar_t* text, int ms = 2800) {
        if (!opt.show_indicator || !hwnd) return;
        const int ui = ui_pct();
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        HFONT font = CreateFontW(-16 * ui / 100, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldf = SelectObject(mem, font);
        RECT tr{0, 0, 0, 0};
        DrawTextW(mem, text, -1, &tr, DT_CALCRECT | DT_SINGLELINE);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const int maxw = mi.rcMonitor.right - mi.rcMonitor.left - 40;
        const int w = std::min(static_cast<int>(tr.right - tr.left) + 40 * ui / 100, maxw), h = 36 * ui / 100;
        const int x = mi.rcMonitor.left + (mi.rcMonitor.right - mi.rcMonitor.left - w) / 2, y = mi.rcMonitor.top + (fullscreen_applied && opt.show_toolbar ? 76 : 14) * ui / 100;   // below the toolbar's row in fullscreen
        if (!indicator) {
            indicator = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                        L"WSM.DesktopMode.Indicator", L"", WS_POPUP, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!indicator) { SelectObject(mem, oldf); DeleteObject(font); DeleteDC(mem); ReleaseDC(nullptr, screen); return; }
        }
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        auto* px = static_cast<uint32_t*>(bits);
        for (int i = 0; i < w * h; ++i) px[i] = 0xD8202020;                      // ~85 % opaque dark grey
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(255, 255, 255));
        RECT dr{0, 0, w, h};
        DrawTextW(mem, text, -1, &dr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(mem, oldf);
        DeleteObject(font);
        for (int i = 0; i < w * h; ++i) px[i] |= 0xFF000000;                       // GDI text leaves alpha 0: make everything opaque
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 235, 0};
        POINT src{0, 0}, pos{x, y};
        SIZE sz{w, h};
        UpdateLayeredWindow(indicator, screen, &pos, &sz, mem, &src, 0, &bf, ULW_ALPHA);
        ShowWindow(indicator, SW_SHOWNA);
        SetWindowPos(indicator, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        SetTimer(hwnd, kIndicatorTimer, ms, nullptr);
    }

    // ------------------------------------------------------------------ toolbar
    std::wstring tb_label(int i) {
        desktop::ScaleMode sc; bool cap;
        { std::lock_guard<std::mutex> lk(mu); sc = scale; cap = captured; }
        switch (static_cast<desktop::TbButton>(i)) {
            case desktop::TbButton::ExitFullscreen: return L"\u2922  Exit full screen";
            case desktop::TbButton::Scale: {
                const wchar_t* n = sc == desktop::ScaleMode::Fit ? L"Fit" : sc == desktop::ScaleMode::Fill ? L"Fill" : sc == desktop::ScaleMode::Integer ? L"Integer" : L"1:1";
                return std::wstring(L"Scale: ") + n;
            }
            case desktop::TbButton::Monitor: return span ? L"Span all" : (L"Display " + std::to_wstring(std::max(monitor_index, 0) + 1));
            case desktop::TbButton::Keyboard: return cap ? L"Keys: Mac" : L"Keys: Windows";
            case desktop::TbButton::Screenshot: return L"Screenshot";
            case desktop::TbButton::Settings: return L"Settings";
            default: return L"\u2715  Close";
        }
    }

    bool tb_create() {
        if (toolbar) return true;
        toolbar = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                  L"WSM.DesktopMode.Toolbar", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        return toolbar != nullptr;
    }

    // Monitor under the pointer (else the window's) decides where the bar sits.
    void tb_position() {
        if (!toolbar || !hwnd) return;
        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFO mi{sizeof(mi)};
        HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
        if (!m) m = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        GetMonitorInfoW(m, &mi);
        tb_ui = ui_pct();
        tbl = desktop::toolbar_layout(mi.rcMonitor.right - mi.rcMonitor.left, tb_ui);
        tb_x = mi.rcMonitor.left + tbl.bar.x;
        tb_y = mi.rcMonitor.top + tbl.bar.y;
    }

    void tb_draw() {
        if (!toolbar) return;
        const int w = tbl.bar.w, h = tbl.bar.h, ui = tb_ui;
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        auto* px = static_cast<uint32_t*>(bits);
        for (int i = 0; i < w * h; ++i) px[i] = 0x00262628;
        SetBkMode(mem, TRANSPARENT);
        HFONT font = CreateFontW(-15 * ui / 100, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldf = SelectObject(mem, font);
        const int rad = 8 * ui / 100;
        for (int i = 0; i < desktop::kTbCount; ++i) {
            const auto& r = tbl.btn[i];
            const bool hot = i == tb_hover, foc = i == tb_focus && tbv.keyboard();
            if (hot || foc) {
                HBRUSH br = CreateSolidBrush(hot ? RGB(74, 74, 80) : RGB(56, 56, 62));
                HPEN pen = CreatePen(foc ? PS_SOLID : PS_NULL, std::max(2 * ui / 100, 1), RGB(10, 132, 255));
                HGDIOBJ ob = SelectObject(mem, br), op = SelectObject(mem, pen);
                RoundRect(mem, r.x, r.y, r.x + r.w, r.y + r.h, rad * 2, rad * 2);
                SelectObject(mem, ob); SelectObject(mem, op); DeleteObject(br); DeleteObject(pen);
            }
            SetTextColor(mem, i == static_cast<int>(desktop::TbButton::Close) ? RGB(255, 140, 130) : RGB(245, 245, 247));
            RECT tr{r.x, r.y, r.x + r.w, r.y + r.h};
            const std::wstring t = tb_label(i);
            DrawTextW(mem, t.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        SelectObject(mem, oldf); DeleteObject(font);
        // Pill mask (anti-aliased corners) + translucency; premultiply.
        const float R = h / 2.0f;
        const int base_a = 238 * tb_alpha / 255;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float cx = x + 0.5f, cy = y + 0.5f, dx = 0, dy = 0;
                if (cx < R) dx = R - cx; else if (cx > w - R) dx = cx - (w - R);
                dy = cy - R;
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float cov = std::clamp(R - dist + 0.5f, 0.0f, 1.0f);
                const int a = static_cast<int>(base_a * cov);
                uint32_t& p = px[y * w + x];
                const uint32_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                p = (static_cast<uint32_t>(a) << 24) | ((r * a / 255) << 16) | ((g * a / 255) << 8) | (b * a / 255);
            }
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        POINT src{0, 0}, pos{tb_x, tb_y};
        SIZE sz{w, h};
        UpdateLayeredWindow(toolbar, screen, &pos, &sz, mem, &src, 0, &bf, ULW_ALPHA);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }

    void tb_show(bool keyboard) {
        if (!fullscreen_applied || !opt.show_toolbar || !hwnd || !tb_create()) return;
        tbv.show(static_cast<int64_t>(GetTickCount64()), keyboard);
        tb_position();
        if (keyboard && tb_focus < 0) tb_focus = 0;
        tb_target = 255;
        SetWindowPos(toolbar, HWND_TOPMOST, tb_x, tb_y, tbl.bar.w, tbl.bar.h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        { std::lock_guard<std::mutex> lk(mu); tb_visible_pub = true; }
        tb_draw();
        SetTimer(hwnd, kToolbarFade, 16, nullptr);
    }
    void tb_hide(bool immediately) {
        tbv.hide();
        tb_focus = -1; tb_hover = -1;
        tb_target = 0;
        { std::lock_guard<std::mutex> lk(mu); tb_visible_pub = false; }
        if (immediately && toolbar) { tb_alpha = 0; ShowWindow(toolbar, SW_HIDE); KillTimer(hwnd, kToolbarFade); }
        else if (toolbar) SetTimer(hwnd, kToolbarFade, 16, nullptr);
    }
    void tb_fade_step() {
        if (!toolbar) { KillTimer(hwnd, kToolbarFade); return; }
        if (tb_alpha < tb_target) tb_alpha = std::min(tb_alpha + 51, tb_target);
        else if (tb_alpha > tb_target) tb_alpha = std::max(tb_alpha - 51, tb_target);
        if (tb_alpha == 0 && tb_target == 0) { ShowWindow(toolbar, SW_HIDE); KillTimer(hwnd, kToolbarFade); return; }   // hidden = gone, so clicks pass through
        tb_draw();
        if (tb_alpha == tb_target) KillTimer(hwnd, kToolbarFade);
    }
    void update_toolbar_timer() {
        if (!hwnd) return;
        if (fullscreen_applied && opt.show_toolbar) SetTimer(hwnd, kToolbarTick, 100, nullptr);
        else KillTimer(hwnd, kToolbarTick);
    }
    void tb_tick() {
        if (!fullscreen_applied || !opt.show_toolbar) return;
        POINT pt{};
        GetCursorPos(&pt);
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        desktop::ToolbarVisibility::In in;
        in.now = static_cast<int64_t>(GetTickCount64());
        HWND under = WindowFromPoint(pt);
        in.over_bar = toolbar && IsWindowVisible(toolbar) && under == toolbar;
        in.button_down = buttons_down != 0;
        if (PtInRect(&wr, pt) && under == hwnd) {
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
            in.at_top_edge = pt.y <= mi.rcMonitor.top;
        }
        const bool was = tbv.visible();
        const bool now_visible = tbv.update(in);
        if (now_visible && !was) tb_show(false);
        else if (!now_visible && was) tb_hide(false);
    }
    void tb_activate(int i) {
        using B = desktop::TbButton;
        switch (static_cast<B>(i)) {
            case B::ExitFullscreen: tb_hide(true); apply_window_mode(false); break;
            case B::Scale: {
                { std::lock_guard<std::mutex> lk(mu);
                  scale = scale == desktop::ScaleMode::Fit ? desktop::ScaleMode::Fill : scale == desktop::ScaleMode::Fill ? desktop::ScaleMode::Integer :
                          scale == desktop::ScaleMode::Integer ? desktop::ScaleMode::Native : desktop::ScaleMode::Fit;
                  need_render = true; }
                request_render(); tb_draw(); break;
            }
            case B::Monitor: move_to_monitor(monitor_cycle_next()); tb_draw(); break;
            case B::Keyboard: toggle_capture(); tb_draw(); break;
            case B::Screenshot: {
                const std::wstring path = save_screenshot_impl(true);
                show_indicator(path.empty() ? L"Screenshot failed" : (L"Screenshot saved and copied: " + path).c_str(), 3500);
                break;
            }
            case B::Settings: if (cb.on_open_settings) cb.on_open_settings(); break;
            case B::Close: tb_hide(true); if (cb.on_closed) cb.on_closed(); break;
            default: break;
        }
        tbv.touch(static_cast<int64_t>(GetTickCount64()));
    }
    // Keys while the bar has keyboard focus (Ctrl+Alt+F10): true = swallowed, never forwarded to the Mac.
    bool tb_key(UINT vk) {
        if (!(tbv.visible() && tbv.keyboard())) return false;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        switch (vk) {
            case VK_LEFT: tb_focus = desktop::toolbar_focus_step(tb_focus, -1); break;
            case VK_RIGHT: tb_focus = desktop::toolbar_focus_step(tb_focus, 1); break;
            case VK_TAB: tb_focus = desktop::toolbar_focus_step(tb_focus, shift ? -1 : 1); break;
            case VK_HOME: tb_focus = 0; break;
            case VK_END: tb_focus = desktop::kTbCount - 1; break;
            case VK_RETURN: case VK_SPACE: if (tb_focus >= 0) tb_activate(tb_focus); break;
            case VK_ESCAPE: case VK_F10: tb_hide(false); break;
            default: return false;
        }
        if (tbv.visible()) tb_draw();
        return true;
    }

    static LRESULT CALLBACK tb_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        switch (msg) {
            case WM_MOUSEACTIVATE: return MA_NOACTIVATE;                // never steal the keyboard from the Mac window
            case WM_ERASEBKGND: return 1;
            case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE;
            case WM_MOUSEMOVE: {
                const int i = desktop::toolbar_hit(self->tbl, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (!self->tb_tracking) { TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0}; TrackMouseEvent(&t); self->tb_tracking = true; }
                self->tbv.touch(static_cast<int64_t>(GetTickCount64()));
                if (i != self->tb_hover) { self->tb_hover = i; self->tb_draw(); }
                return 0;
            }
            case WM_MOUSELEAVE: self->tb_tracking = false; if (self->tb_hover != -1) { self->tb_hover = -1; self->tb_draw(); } return 0;
            case WM_LBUTTONDOWN: return 0;                              // swallowed: clicks on the bar are never forwarded to the Mac
            case WM_LBUTTONUP: { const int i = desktop::toolbar_hit(self->tbl, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)); if (i >= 0) self->tb_activate(i); return 0; }
            case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MOUSEWHEEL: return 0;
            default: break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    // ------------------------------------------------------------------ screenshot
    // The Mac's own frame at guest resolution (not the scaled, letterboxed window): PNG in Pictures\\WSM + clipboard.
    std::wstring save_screenshot_impl(bool clipboard) {
        std::vector<uint8_t> px;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!tex || !device) return L"";
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &stg))) return L"";
            context->CopyResource(stg.Get(), tex.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return L"";
            w = static_cast<int>(td.Width); h = static_cast<int>(td.Height);
            px.resize(static_cast<size_t>(w) * h * 4);
            for (int y = 0; y < h; ++y) std::memcpy(&px[static_cast<size_t>(y) * w * 4], static_cast<uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(w) * 4);
            context->Unmap(stg.Get(), 0);
        }
        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;           // the X byte is not alpha
        std::wstring dir = opt.screenshot_dir;
        if (dir.empty()) {
            PWSTR pics = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics)) && pics) dir = std::wstring(pics) + L"\\WSM";
            CoTaskMemFree(pics);
        }
        if (dir.empty()) return L"";
        CreateDirectoryW(dir.c_str(), nullptr);
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t name[64];
        swprintf(name, 64, L"\\Mac %04d-%02d-%02d %02d.%02d.%02d.png", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const std::wstring path = dir + name;
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        bool ok = false;
        {
            ComPtr<IWICImagingFactory> f;
            ComPtr<IWICBitmapEncoder> enc;
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapFrameEncode> frame;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
                SUCCEEDED(f->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))) {
                WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                ok = SUCCEEDED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h))) && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
                     SUCCEEDED(frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w) * 4, static_cast<UINT>(px.size()), px.data())) &&
                     SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
            }
        }
        if (SUCCEEDED(co)) CoUninitialize();
        if (clipboard && hwnd && OpenClipboard(hwnd)) {
            EmptyClipboard();
            const size_t bytes = sizeof(BITMAPINFOHEADER) + px.size();
            if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                auto* bi = static_cast<BITMAPINFOHEADER*>(GlobalLock(g));
                *bi = {sizeof(BITMAPINFOHEADER), w, h, 1, 32, BI_RGB, static_cast<DWORD>(px.size()), 0, 0, 0, 0};
                auto* dst = reinterpret_cast<uint8_t*>(bi + 1);
                for (int y = 0; y < h; ++y) std::memcpy(dst + static_cast<size_t>(y) * w * 4, &px[static_cast<size_t>(h - 1 - y) * w * 4], static_cast<size_t>(w) * 4);   // bottom-up
                GlobalUnlock(g);
                if (!SetClipboardData(CF_DIB, g)) GlobalFree(g);
            }
            CloseClipboard();
        }
        return ok ? path : L"";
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
                else if (wp == CmdFilter) { std::lock_guard<std::mutex> lk(mu); filter = static_cast<desktop::Filter>(lp); need_render = true; request_render(); }
                else if (wp == CmdSharpen) { std::lock_guard<std::mutex> lk(mu); sharpen = desktop::clamp_sharpen(static_cast<float>(lp) / 1000.0f); need_render = true; request_render(); }
                else if (wp == CmdMonitor) move_to_monitor(static_cast<int>(lp));
                else if (wp == CmdToolbar) { if (lp) tb_show(true); else tb_hide(false); }
                return 0;
            case WM_DT_QUIT: DestroyWindow(h); return 0;
            case WM_DESTROY: PostQuitMessage(0); return 0;
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); { std::lock_guard<std::mutex> lk(mu); need_render = true; } render(); return 0; }
            case WM_SIZE: if (wp != SIZE_MINIMIZED) { resize_swapchain(); render(); } return 0;
            case WM_DISPLAYCHANGE: if (fullscreen_applied) { place_fullscreen(); tb_position(); } return 0;
            case WM_DPICHANGED: {
                if (!fullscreen_applied) {
                    const RECT* r = reinterpret_cast<const RECT*>(lp);
                    SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
                }
                return 0;
            }
            case WM_TIMER:
                if (wp == kIndicatorTimer) { KillTimer(h, kIndicatorTimer); if (indicator) ShowWindow(indicator, SW_HIDE); }
                else if (wp == kToolbarTick) tb_tick();
                else if (wp == kToolbarFade) tb_fade_step();
                else if (wp == kEscHold) {                                  // Esc held: leave full screen (never trap the user)
                    KillTimer(h, kEscHold);
                    if (fullscreen_applied && key_down[VK_ESCAPE]) {
                        release_all_keys();
                        apply_window_mode(false);
                        show_indicator(L"Left full screen (Esc held)  \u2022  Ctrl+Alt+Enter: full screen again", 3500);
                    }
                }
                return 0;
            case WM_SETFOCUS: {
                { std::lock_guard<std::mutex> lk(mu); focused = true; }
                install_hook();
                if (cb.on_focus_gained) cb.on_focus_gained();
                if (entry_hint_pending && fullscreen_applied) { entry_hint_pending = false; show_entry_hint(); }
                else { bool c; { std::lock_guard<std::mutex> lk(mu); c = captured; }
                  show_indicator(c ? L"Keyboard captured by the Mac   (Ctrl+Alt+Win to release)" : L"Keyboard released to Windows   (Ctrl+Alt+Win to capture)"); }
                return 0;
            }
            case WM_KILLFOCUS:
                { std::lock_guard<std::mutex> lk(mu); focused = false; }
                remove_hook();
                release_all_keys();
                KillTimer(h, kEscHold);
                std::memset(tb_swallowed, 0, sizeof(tb_swallowed));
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
                if (wp == VK_PACKET) { if (down) packet_pending = true; return 0; }
                if (wp == VK_PROCESSKEY) {                         // a key an input method took anyway (ime_keys.hpp)
                    wp = wsm::compositor::process_key_vk(lp);
                    if (!wp) return 0;
                }
                if (wp == VK_CONTROL && !(lp & (1 << 24))) {      // AltGr = fake Left Ctrl + Right Alt with one timestamp: drop the Ctrl
                    MSG next{};
                    if (PeekMessageW(&next, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) && next.wParam == VK_MENU && (next.lParam & (1 << 24)) &&
                        next.time == static_cast<DWORD>(GetMessageTime())) return 0;
                }
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                if (wp < 256 && !down && tb_swallowed[wp]) { tb_swallowed[wp] = false; return 0; }       // release of a key the toolbar ate
                if (down && ctrl && alt && wp == VK_F10 && fullscreen_applied && opt.show_toolbar) {      // Ctrl+Alt+F10: toolbar, keyboard-operated
                    if (tbv.visible() && tbv.keyboard()) tb_hide(false); else tb_show(true);
                    tb_swallowed[wp] = true; return 0;
                }
                if (down && wp < 256 && tb_key(static_cast<UINT>(wp))) { tb_swallowed[wp] = true; return 0; }
                if (wp == VK_ESCAPE) {                                                                    // hold Esc 1.5 s: leave full screen
                    if (down && !(lp & (1 << 30)) && fullscreen_applied) SetTimer(h, kEscHold, kEscHoldMs, nullptr);
                    else if (!down) KillTimer(h, kEscHold);
                }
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
        WNDCLASSW tc{};
        tc.lpfnWndProc = tb_proc;
        tc.hInstance = wc.hInstance;
        tc.lpszClassName = L"WSM.DesktopMode.Toolbar";
        tc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&tc);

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
        wsm::compositor::disable_windows_ime(hwnd);
        thread_id = GetCurrentThreadId();
        fullscreen_applied = opt.fullscreen;
        std::string err;
        if (!create_device(err) || !create_swapchain(err)) { DestroyWindow(hwnd); hwnd = nullptr; signal_ready(false, err); return; }
        { std::lock_guard<std::mutex> lk(mu); fullscreen = opt.fullscreen; scale = opt.scale; captured = opt.capture_system_keys;
          filter = opt.filter; sharpen = desktop::clamp_sharpen(opt.sharpen); }
        if (opt.fullscreen && opt.span && monitors().size() > 1) { span = true; place_fullscreen(); resize_swapchain(); }
        entry_hint_pending = opt.fullscreen;
        update_toolbar_timer();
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
        if (toolbar) { DestroyWindow(toolbar); toolbar = nullptr; }
        {
            std::lock_guard<std::mutex> lk(mu);
            if (context) context->ClearState();
            rtv.Reset(); srv.Reset(); tex.Reset(); swap.Reset(); linear.Reset(); point.Reset(); vs.Reset(); ps.Reset(); ps_hq.Reset(); cbuf.Reset();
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

void DesktopWindow::set_filter(desktop::Filter f) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdFilter, static_cast<LPARAM>(f));
}
void DesktopWindow::set_sharpen(float amount) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdSharpen, static_cast<LPARAM>(std::lround(desktop::clamp_sharpen(amount) * 1000.0f)));
}
void DesktopWindow::set_monitor(int index) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdMonitor, static_cast<LPARAM>(index));
}
void DesktopWindow::show_toolbar(bool on) {
    if (impl_->hwnd && impl_->open.load()) PostMessageW(impl_->hwnd, WM_DT_COMMAND, CmdToolbar, on ? 1 : 0);
}
std::wstring DesktopWindow::save_screenshot(bool clipboard) { return impl_->open.load() ? impl_->save_screenshot_impl(clipboard) : L""; }

DesktopWindow::Info DesktopWindow::info() const {
    Info i;
    std::lock_guard<std::mutex> lk(impl_->mu);
    i.open = impl_->open.load();
    i.fullscreen = impl_->fullscreen; i.keys_captured = impl_->captured; i.focused = impl_->focused;
    i.monitor = impl_->monitor_index; i.client_w = impl_->client_w; i.client_h = impl_->client_h;
    i.source_w = impl_->src_w; i.source_h = impl_->src_h; i.scale = impl_->scale;
    i.frames_rendered = impl_->frames; i.uploads = impl_->uploads; i.adapter = impl_->adapter;
    i.filter = impl_->filter; i.filter_used = impl_->filter_used; i.sharpen = impl_->sharpen;
    i.dest_w = impl_->dest_w; i.dest_h = impl_->dest_h; i.span = impl_->span; i.toolbar_visible = impl_->tb_visible_pub; i.hq_filters = impl_->hq_ok;
    i.exclusive = impl_->opt.exclusive; i.tearing = impl_->tearing; i.frame_stats_ok = impl_->frame_stats_ok; i.present_mode = impl_->present_mode_str;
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
