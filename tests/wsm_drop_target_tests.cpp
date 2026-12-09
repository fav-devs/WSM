// Real OLE round trip, no Mac: a file is dragged with DoDragDrop (synthetic mouse input) and dropped on a compositor window. The window's
// IDropTarget must report the path AND the pointer position, in the window-local runtime points the mouse events use.
#include "wsm/compositor.hpp"
#include <windows.h>
#include <shlobj.h>
#include <atomic>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// A minimal data object that offers one CF_HDROP.
struct FileData : IDataObject {
    std::wstring path; LONG refs = 1;
    explicit FileData(std::wstring p) : path(std::move(p)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** o) override { if (id == IID_IUnknown || id == IID_IDataObject) { *o = static_cast<IDataObject*>(this); AddRef(); return S_OK; } *o = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&refs); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* f, STGMEDIUM* m) override {
        if (f->cfFormat != CF_HDROP) return DV_E_FORMATETC;
        const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
        HGLOBAL g = GlobalAlloc(GHND, bytes);
        auto* d = static_cast<DROPFILES*>(GlobalLock(g));
        d->pFiles = sizeof(DROPFILES); d->fWide = TRUE;
        memcpy(reinterpret_cast<BYTE*>(d) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(g);
        m->tymed = TYMED_HGLOBAL; m->hGlobal = g; m->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* f) override { return f->cfFormat == CF_HDROP && (f->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* o) override { o->ptd = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
};
struct Source : IDropSource {
    LONG refs = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** o) override { if (id == IID_IUnknown || id == IID_IDropSource) { *o = static_cast<IDropSource*>(this); AddRef(); return S_OK; } *o = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&refs); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keys) override { if (esc) return DRAGDROP_S_CANCEL; if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP; return S_OK; }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};
static void move_to(int x, int y) {   // real input (SetCursorPos does not feed DoDragDrop's mouse loop)
    INPUT i{}; i.type = INPUT_MOUSE;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    i.mi.dx = static_cast<LONG>((x - vx) * 65535.0 / (vw - 1)) + 1; i.mi.dy = static_cast<LONG>((y - vy) * 65535.0 / (vh - 1)) + 1;
    i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &i, sizeof(i));
}
static void mouse(DWORD flags) { INPUT i{}; i.type = INPUT_MOUSE; i.mi.dwFlags = flags; SendInput(1, &i, sizeof(i)); }

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);
    using namespace wsm::compositor;
    std::atomic<int> drops{0}, plain_drops{0};
    std::atomic<int> dx{-1}, dy{-1};
    std::wstring dropped;
    InputCallbacks cb;
    cb.on_files_dropped_at = [&](uint64_t id, int x, int y, const std::vector<std::wstring>& paths) { if (id == 701 && !paths.empty()) { dropped = paths[0]; dx = x; dy = y; ++drops; } };
    cb.on_files_dropped = [&](uint64_t, const std::vector<std::wstring>&) { ++plain_drops; };
    RootlessCompositor c;
    std::string error;
    CHECK(c.start(cb, error));
    const std::string title = "WSM drop probe " + std::to_string(GetCurrentProcessId());
    wsm::proto::WindowDescriptor d{};
    d.window_id = 701; d.pid = GetCurrentProcessId(); d.visible = 1; d.style_flags = 1u << 3; d.bounds = {300, 200, 500, 400};
    CHECK(c.create_or_update_window(d, title));
    HWND w = nullptr;
    for (int i = 0; i < 100 && !w; ++i) { Sleep(10); w = FindWindowA("WsmRootlessWindowClass", title.c_str()); }
    CHECK(w != nullptr);
    if (!w) return 1;
    SetWindowPos(w, HWND_TOPMOST, 300, 200, 500, 400, SWP_NOACTIVATE);
    std::vector<uint32_t> px(500 * 400, 0xff336699u);
    c.present_bgra_frame(701, 500, 400, 500 * 4, reinterpret_cast<uint8_t*>(px.data()));
    Sleep(700);
    RECT r{}; GetWindowRect(w, &r);
    const int tx = r.left + 150, ty = r.top + 90;            // client point (150, 90), the scale is 1.0

    // The button goes down on a window of ours at the left of the target (never on the compositor window: it would capture the mouse).
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"WsmDropSrc"; RegisterClassW(&wc);
    HWND srcw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"src", WS_POPUP | WS_VISIBLE, std::max<LONG>(0, r.left - 140), r.top, 120, 120, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(srcw != nullptr);
    std::thread watchdog([] { Sleep(20000); mouse(MOUSEEVENTF_LEFTUP); std::cerr << "watchdog: drop test hung" << std::endl; ExitProcess(2); });
    watchdog.detach();
    { MSG m; for (int i = 0; i < 20; ++i) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); } }
    RECT sr{}; GetWindowRect(srcw, &sr);
    const int sx = sr.left + 40, sy = sr.top + 40;
    auto* data = new FileData(L"C:\\Users\\test\\Documents\\report 1.txt");
    auto* src = new Source();
    move_to(sx, sy);
    Sleep(100);
    mouse(MOUSEEVENTF_LEFTDOWN);
    { MSG m; for (int i = 0; i < 15; ++i) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); } }   // let the press register before the drag starts
    std::cout << "button down: " << ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? "yes" : "no") << std::endl;
    std::thread mover([&] {
        Sleep(300);
        for (int i = 1; i <= 10; ++i) { move_to(sx + (tx - sx) * i / 10, sy + (ty - sy) * i / 10); Sleep(40); }
        Sleep(300);
        mouse(MOUSEEVENTF_LEFTUP);
    });
    DWORD effect = 0;
    const HRESULT hr = DoDragDrop(data, src, DROPEFFECT_COPY, &effect);
    mover.join();
    std::cout << "DoDragDrop hr=" << std::hex << hr << std::dec << " effect=" << effect << " drops=" << drops << " at (" << dx << "," << dy << ")\n";
    CHECK(hr == DRAGDROP_S_DROP);
    CHECK(effect == DROPEFFECT_COPY);
    CHECK(drops == 1);
    CHECK(plain_drops == 0);                                  // the position-aware callback wins
    CHECK(dropped == L"C:\\Users\\test\\Documents\\report 1.txt");
    CHECK(std::abs(dx - 150) <= 2 && std::abs(dy - 90) <= 2);
    DestroyWindow(srcw);
    data->Release(); src->Release();
    c.stop();
    if (!failures) std::cout << "wsm_drop_target_tests: all passed\n";
    return failures ? 1 : 0;
}
