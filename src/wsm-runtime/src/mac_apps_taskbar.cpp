// The "Mac apps" taskbar button and its jump list. See mac_apps_taskbar.hpp.
#include "mac_apps_taskbar.hpp"

#include <windows.h>
#include <objbase.h>
#include <objectarray.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <chrono>
#include <filesystem>

#include "wsm/tray_icon.hpp"

#pragma comment(lib, "propsys.lib")

namespace wsm::runtime {
namespace {
constexpr UINT kMsgStop = WM_APP + 40;
constexpr UINT kMsgMenu = WM_APP + 41;   // the menu opens from the queue, not inside a message the shell sent
constexpr UINT_PTR kTimer = 1;
const wchar_t* const kClass = L"WSM.MacAppsButton";
const char* const kCategories[] = {"Running on the Mac", "In the Mac menu bar", "Open in windows"};

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 1 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
void set_string_prop(IPropertyStore* props, const PROPERTYKEY& key, const wchar_t* value) {
    PROPVARIANT v;
    if (SUCCEEDED(InitPropVariantFromString(value, &v))) { props->SetValue(key, v); PropVariantClear(&v); }
}

// One jump list entry: wsmlaunch.exe --mac-app activate <bundle>, with the app's cached icon.
IShellLinkW* make_link(const macapps::TaskbarEntry& e, const std::wstring& launcher, const std::wstring& fallback_icon,
                       const std::string& root) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return nullptr;
    link->SetPath(launcher.c_str());
    link->SetArguments(widen(e.arguments).c_str());
    std::error_code ec;
    // e.bundle passed macapps::bundle_valid (letters, digits, '.', '-'), so it is safe in a path.
    const std::wstring icon = widen(root + "\\runtime\\apps\\icons\\" + e.bundle + ".ico");
    link->SetIconLocation(std::filesystem::exists(icon, ec) ? icon.c_str() : fallback_icon.c_str(), 0);
    link->SetDescription(widen(e.title).c_str());
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&props)))) {
        set_string_prop(props, PKEY_Title, widen(e.title).c_str());
        props->Commit();
        props->Release();
    }
    return link;
}
}  // namespace

struct MacAppsTaskbar::Proc {
    static LRESULT CALLBACK wnd(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<MacAppsTaskbar*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<MacAppsTaskbar*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        switch (msg) {
        case WM_TIMER:
            if (wp == kTimer) self->tick(h);
            return 0;
        case WM_QUERYOPEN:                       // a click on the (minimized) button: the menu, never a window
            PostMessageW(h, kMsgMenu, 0, 0);
            return FALSE;
        case WM_SYSCOMMAND:
            if ((wp & 0xFFF0) == SC_RESTORE || (wp & 0xFFF0) == SC_MAXIMIZE) { PostMessageW(h, kMsgMenu, 0, 0); return 0; }
            break;
        case kMsgMenu: {
            MSG dup;                             // one click can arrive as both messages above
            while (PeekMessageW(&dup, h, kMsgMenu, kMsgMenu, PM_REMOVE)) {}
            self->show_menu(h);
            return 0;
        }
        case WM_CLOSE:                           // "Close window" in the taskbar: hide until wsmd restarts
            if (!self->stopping_.load()) {
                self->dismissed_ = true;
                ShowWindow(h, SW_HIDE);
                self->shown_ = false;
                return 0;
            }
            DestroyWindow(h);
            return 0;
        case kMsgStop:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            KillTimer(h, kTimer);
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

MacAppsTaskbar::MacAppsTaskbar(std::string wsm_root, std::string bin_dir, SectionFn section, ActionFn action)
    : root_(std::move(wsm_root)), bin_(std::move(bin_dir)), section_(std::move(section)), action_(std::move(action)) {}

MacAppsTaskbar::~MacAppsTaskbar() { stop(); }

void MacAppsTaskbar::start() {
    if (thread_.joinable()) return;
    stopping_ = false;
    thread_ = std::thread([this] { run(); });
}

void MacAppsTaskbar::stop() {
    if (!thread_.joinable()) return;
    stopping_ = true;
    if (auto h = static_cast<HWND>(hwnd_.load())) PostMessageW(h, kMsgStop, 0, 0);
    thread_.join();
}

void MacAppsTaskbar::update(std::vector<macapps::TaskbarEntry> entries) {
    std::lock_guard<std::mutex> lk(mu_);
    pending_ = std::move(entries);
    have_pending_ = true;
}

void MacAppsTaskbar::run() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = Proc::wnd;
    wc.hInstance = inst;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    // A real top-level window (only those get taskbar buttons), parked off screen and kept minimized.
    HWND h = CreateWindowExW(WS_EX_APPWINDOW, kClass, L"Mac apps", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             -32000, -32000, 1, 1, nullptr, nullptr, inst, this);
    if (!h) { if (SUCCEEDED(co)) CoUninitialize(); return; }
    // Its own taskbar group, not pinnable (a pin would start nothing useful). PreventPinning goes first.
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&props)))) {
        PROPVARIANT v;
        if (SUCCEEDED(InitPropVariantFromBoolean(TRUE, &v))) { props->SetValue(PKEY_AppUserModel_PreventPinning, v); PropVariantClear(&v); }
        set_string_prop(props, PKEY_AppUserModel_ID, kAppId);
        props->Release();
    }
    const std::wstring ico = widen(bin_ + "\\wsm.ico");
    if (auto big = static_cast<HICON>(LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_LOADFROMFILE)))
        SendMessageW(h, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
    if (auto small = static_cast<HICON>(LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE)))
        SendMessageW(h, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small));
    hwnd_ = h;
    if (stopping_) PostMessageW(h, kMsgStop, 0, 0);
    SetTimer(h, kTimer, 1000, nullptr);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    hwnd_ = nullptr;
    // Leave nothing behind: an old list would still show after WSM quits.
    ICustomDestinationList* dl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_DestinationList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dl)))) {
        dl->DeleteList(kAppId);
        dl->Release();
    }
    UnregisterClassW(kClass, inst);
    if (SUCCEEDED(co)) CoUninitialize();
}

void MacAppsTaskbar::tick(void* hwnd) {
    HWND h = static_cast<HWND>(hwnd);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (have_pending_) { applied_ = std::move(pending_); have_pending_ = false; }
    }
    const bool want = !dismissed_ && macapps::taskbar_button_wanted(applied_);
    if (want != shown_) {
        ShowWindow(h, want ? SW_SHOWMINNOACTIVE : SW_HIDE);
        shown_ = want;
    }
    if (throttle_.due(applied_, now_ms())) {
        commit_jump_list(applied_);
        throttle_.committed(applied_, now_ms());
    }
}

void MacAppsTaskbar::commit_jump_list(const std::vector<macapps::TaskbarEntry>& all) {
    ICustomDestinationList* dl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_DestinationList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dl)))) return;
    dl->SetAppID(kAppId);
    if (all.empty()) { dl->DeleteList(kAppId); dl->Release(); return; }
    UINT slots = 0;
    IObjectArray* removed = nullptr;
    if (FAILED(dl->BeginList(&slots, IID_PPV_ARGS(&removed)))) { dl->Release(); return; }
    std::vector<std::string> removed_args;
    UINT n = 0;
    if (removed && SUCCEEDED(removed->GetCount(&n))) {
        for (UINT i = 0; i < n; ++i) {
            IShellLinkW* l = nullptr;
            if (FAILED(removed->GetAt(i, IID_PPV_ARGS(&l)))) continue;
            wchar_t args[1024]{};
            if (SUCCEEDED(l->GetArguments(args, 1024))) removed_args.push_back(narrow(args));
            l->Release();
        }
    }
    if (removed) removed->Release();
    const auto entries = macapps::without_removed(all, removed_args);

    const std::wstring launcher = widen(bin_ + "\\wsmlaunch.exe"), fallback_icon = widen(bin_ + "\\wsm.ico");
    // Custom categories are hidden when "Show recently opened items in Jump Lists" is off
    // (AppendCategory fails): those entries become tasks instead, so the list is never empty.
    IObjectCollection* tasks = nullptr;
    CoCreateInstance(CLSID_EnumerableObjectCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tasks));
    UINT task_count = 0;
    for (const char* cat : kCategories) {
        IObjectCollection* col = nullptr;
        if (FAILED(CoCreateInstance(CLSID_EnumerableObjectCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&col)))) continue;
        UINT count = 0;
        std::vector<IShellLinkW*> links;
        for (const auto& e : entries) {
            if (e.category != cat) continue;
            if (IShellLinkW* l = make_link(e, launcher, fallback_icon, root_)) { col->AddObject(l); links.push_back(l); ++count; }
        }
        bool placed = count == 0;
        IObjectArray* arr = nullptr;
        if (count && SUCCEEDED(col->QueryInterface(IID_PPV_ARGS(&arr)))) {
            placed = SUCCEEDED(dl->AppendCategory(widen(cat).c_str(), arr));
            arr->Release();
        }
        if (!placed && tasks) for (auto* l : links) { tasks->AddObject(l); ++task_count; }
        for (auto* l : links) l->Release();
        col->Release();
    }
    if (tasks) {
        IObjectArray* arr = nullptr;
        if (task_count && SUCCEEDED(tasks->QueryInterface(IID_PPV_ARGS(&arr)))) { dl->AddUserTasks(arr); arr->Release(); }
        tasks->Release();
    }
    if (FAILED(dl->CommitList())) dl->AbortList();
    dl->Release();
}

void MacAppsTaskbar::show_menu(void* hwnd) {
    HWND h = static_cast<HWND>(hwnd);
    if (!section_) return;
    const macapps::TraySection sec = section_();
    HMENU menu = CreatePopupMenu();
    if (sec.items.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0xFFFF, L"Running on the Mac: not connected");
    else TrayIcon::append_mac_apps(menu, sec);
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(h);   // so the menu closes when the user clicks elsewhere
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                                                      pt.x, pt.y, 0, h, nullptr));
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd && action_)
        if (auto c = macapps::decode_tray_id(sec, static_cast<int>(cmd))) action_(c->bundle, c->verb);
}

}  // namespace wsm::runtime
