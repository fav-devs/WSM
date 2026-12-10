// WsmManager.exe — True Native Win32 + Windows 11 DWM Dark/Mica + Embedded WebView2 Desktop Application
// No external Edge browser window, no --app= flag, no browser chrome.
// Automatically starts wsmd.exe in the background and hosts the WSM Manager interface inside a native HWND.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <wrl.h>
#include <WebView2.h>

#include "wsm/paths.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/shell_frame.hpp"
#include "wsm/session_secret.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
std::atomic<bool> g_password_busy{false};
constexpr UINT kPasswordResult = WM_APP + 42;
struct PasswordResult { bool ok; std::string error; bool get = false; };

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring json_string(const std::wstring& value) {
    std::wstring out = L"\"";
    for (wchar_t c : value) {
        if (c == L'\\' || c == L'\"') { out += L'\\'; out += c; }
        else if (c == L'\n') out += L"\\n";
        else if (c == L'\r') out += L"\\r";
        else if (c == L'\t') out += L"\\t";
        else if (c >= 32) out += c;
    }
    return out + L"\"";
}

void send_password_result(const wchar_t* action, bool ok, const std::string& value) {
    if (!g_webview) return;
    std::wstring json = L"{\"type\":\"runtimePassword\",\"action\":" + json_string(action) +
        L",\"ok\":" + (ok ? L"true" : L"false") + (ok && wcscmp(action, L"get") == 0 ? L",\"password\":" : L",\"message\":") +
        json_string(utf8_to_wide(value)) + L"}";
    g_webview->PostWebMessageAsJson(json.c_str());
}

// Full session password (docs/full-session.md): read natively from the DPAPI file, handed to the page only on "Reveal".
void send_full_session_password(bool ok, const std::string& value) {
    if (!g_webview) return;
    std::wstring json = std::wstring(L"{\"type\":\"fullSessionPassword\",\"ok\":") + (ok ? L"true" : L"false") +
        (ok ? L",\"password\":" : L",\"message\":") + json_string(utf8_to_wide(value)) + L"}";
    g_webview->PostWebMessageAsJson(json.c_str());
}

bool is_wsmd_listening() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(17421);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        ok = (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        closesocket(s);
    }
    WSACleanup();
    return ok;
}

// Wakes (resumes or boots) the macOS runtime through wsmd, so a password change never fails only
// because the runtime was paused while idle. Waits for wsmd's answer, at most ~3 minutes.
void wake_runtime() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        DWORD timeout = 180000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(17421);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            const char req[] = "POST /api/vm/start HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(s, req, static_cast<int>(sizeof(req) - 1), 0);
            char buf[512];
            while (recv(s, buf, sizeof(buf), 0) > 0) {}
        }
        closesocket(s);
    }
    WSACleanup();
}

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

void ensure_wsmd_running() {
    if (is_wsmd_listening()) return;
    std::wstring wsmd_path = exe_dir() + L"\\wsmd.exe";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(wsmd_path.c_str(), nullptr, nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, exe_dir().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        for (int i = 0; i < 40; ++i) {
            Sleep(80);
            if (is_wsmd_listening()) break;
        }
    }
}

// Watchdog: while the Manager is open, a wsmd that was up and then vanished (a crash, e.g. inside a
// vendor graphics driver) is started again, at most 3 times per minute. The macOS runtime (QEMU) keeps
// running without wsmd, but the windows and input bridge are wsmd's.
constexpr UINT_PTR kWsmdWatchdogTimer = 0x57D;
void wsmd_watchdog_tick() {
    static bool was_up = false;
    static ULONGLONG recent[3] = {0, 0, 0};
    static int next = 0;
    if (is_wsmd_listening()) { was_up = true; return; }
    if (!was_up) return;
    const ULONGLONG now = GetTickCount64();
    if (recent[next] != 0 && now - recent[next] < 60000) return;   // 3 restarts already within a minute
    recent[next] = now; next = (next + 1) % 3;
    ensure_wsmd_running();
}

// ---------- WinUI Manager (src/wsm-manager-winui) ----------
// Opt-in for now: "--winui" on the command line, WSM_MANAGER_UI=winui, or "winui" in <root>\runtime\config\manager-ui.
// "--webview" always keeps the WebView2 window. The WinUI app is published to <bin>\winui\ (scripts/build-manager-winui.ps1
// or the WSM_BUILD_WINUI_MANAGER CMake option). Without it, or if it fails to start, the WebView2 window opens as before.
bool want_winui() {
    const wchar_t* cmd = GetCommandLineW();
    if (wcsstr(cmd, L"--webview")) return false;
    if (wcsstr(cmd, L"--winui")) return true;
    wchar_t env[16] = {};
    if (GetEnvironmentVariableW(L"WSM_MANAGER_UI", env, 16) > 0) return _wcsicmp(env, L"winui") == 0;
    std::ifstream f(wsm::core::resolve_wsm_root() + "\\runtime\\config\\manager-ui");
    std::string line;
    if (!std::getline(f, line)) return false;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line == "winui";
}

// Starts the WinUI Manager and stays alive as its wsmd watchdog until it exits. Returns false (and starts nothing
// lasting) when the app is missing or dies at once, so the caller falls back to the WebView2 window.
bool run_winui_manager(int& exit_code) {
    const std::wstring exe = exe_dir() + L"\\winui\\WsmManagerWinUI.exe";
    if (!std::filesystem::exists(exe)) return false;
    // The WinUI app resolves the WSM root like wsm::core::resolve_wsm_root; pass ours so both agree.
    SetEnvironmentVariableW(L"WSM_ROOT", utf8_to_wide(wsm::core::resolve_wsm_root()).c_str());
    std::wstring cmd = L"\"" + exe + L"\"";
    if (wcsstr(GetCommandLineW(), L"--settings")) cmd += L" --settings";
    if (wcsstr(GetCommandLineW(), L"--setup")) cmd += L" --setup";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring dir = exe_dir() + L"\\winui";
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    AllowSetForegroundWindow(pi.dwProcessId);
    const ULONGLONG started = GetTickCount64();
    for (;;) {
        if (WaitForSingleObject(pi.hProcess, 5000) != WAIT_TIMEOUT) break;
        wsmd_watchdog_tick();
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (code != 0 && GetTickCount64() - started < 4000) return false;   // crashed while starting: use the WebView2 window
    exit_code = static_cast<int>(code);
    return true;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER:
            if (wParam == kWsmdWatchdogTimer) { wsmd_watchdog_tick(); return 0; }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case kPasswordResult: {
            auto* result = reinterpret_cast<PasswordResult*>(lParam);
            g_password_busy = false;
            if (result) { send_password_result(result->get ? L"get" : L"set", result->ok, result->error); delete result; }
            return 0;
        }
        case WM_SETTINGCHANGE:                       // the user switched light/dark or transparency: follow it
            if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0)
                wsm::runtime::frame::apply_frame(hwnd, wsm::runtime::frame::Kind::MainWindow);
            break;
        case WM_SIZE:
            if (g_controller) {
                RECT bounds{};
                GetClientRect(hwnd, &bounds);
                g_controller->put_Bounds(bounds);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 960;
            mmi->ptMinTrackSize.y = 640;
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    ensure_wsmd_running();

    if (want_winui()) {
        int code = 0;
        if (run_winui_manager(code)) { CoUninitialize(); return code; }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = L"WsmNativeManagerWindow";
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, 0));
    RegisterClassExW(&wc);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int w = 1280, h = 820;
    int x = (sw - w) / 2, y = (sh - h) / 2;

    HWND hwnd = CreateWindowExW(
        0, L"WsmNativeManagerWindow", L"WSM",
        WS_OVERLAPPEDWINDOW, x, y, w, h,
        nullptr, nullptr, hInstance, nullptr
    );
    if (!hwnd) {
        CoUninitialize();
        return 1;
    }

    // Enable Windows 11 Immersive Dark Titlebar & Mica Backdrop
    // Title bar follows the system theme (it was always dark, which looked wrong next to the light page); Mica where supported.
    wsm::runtime::frame::apply_frame(hwnd, wsm::runtime::frame::Kind::MainWindow);

    SetTimer(hwnd, kWsmdWatchdogTimer, 5000, nullptr);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    std::wstring user_data_dir = utf8_to_wide(wsm::core::resolve_wsm_root() + "\\cache\\webview2");
    std::filesystem::create_directories(user_data_dir);

    CreateCoreWebView2EnvironmentWithOptions(
        nullptr, user_data_dir.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(result) || !env) return result;
                env->CreateCoreWebView2Controller(
                    hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [hwnd](HRESULT res, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(res) || !ctrl) return res;
                            g_controller = ctrl;
                            g_controller->get_CoreWebView2(&g_webview);

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(g_webview->get_Settings(&settings))) {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                            }

                            RECT bounds{};
                            GetClientRect(hwnd, &bounds);
                            g_controller->put_Bounds(bounds);
                            // Transparent WebView so the window's Mica backdrop shows through.
                            ComPtr<ICoreWebView2Controller2> c2;
                            if (SUCCEEDED(g_controller.As(&c2))) c2->put_DefaultBackgroundColor({0, 0, 0, 0});
                            const bool ready = std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\config\\runtime-ready.json");
                            std::wstring url = ready ? L"http://127.0.0.1:17421/" : L"http://127.0.0.1:17421/setup";
                            if (ready && wcsstr(GetCommandLineW(), L"--settings")) url += L"#settings";
                            else if (ready && wcsstr(GetCommandLineW(), L"--snapshots")) url += L"#snapshots";
                            // Drag and drop: the page posts dropped files ("install"); a web page
                            // can't see file paths, so the host reads them and hands them back.
                            g_webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [hwnd](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR raw_source = nullptr;
                                        std::wstring source;
                                        if (SUCCEEDED(args->get_Source(&raw_source)) && raw_source) source = raw_source;
                                        CoTaskMemFree(raw_source);
                                        const std::wstring allowed = L"http://127.0.0.1:17421/";
                                        const bool trusted = source == allowed || source.rfind(allowed + L"#", 0) == 0;
                                        LPWSTR raw_message = nullptr;
                                        if (trusted && SUCCEEDED(args->TryGetWebMessageAsString(&raw_message)) && raw_message) {
                                            std::wstring message(raw_message); CoTaskMemFree(raw_message);
                                            if (message == L"full-session-password:get") {
                                                std::string pw, error;
                                                const bool ok = wsm::runtime::fullsession::load_password(wsm::core::resolve_wsm_root(), pw, error);
                                                send_full_session_password(ok, ok ? pw : error);
                                                pw.assign(pw.size(), '\0');
                                                return S_OK;
                                            }
                                            if (message == L"runtime-password:capabilities") {
                                                send_password_result(L"capabilities", true, "");
                                                return S_OK;
                                            }
                                            if (message == L"runtime-password:get" &&
                                                wsm::runtime::runtime_password_pending(wsm::core::resolve_wsm_root())) {
                                                // An earlier change was interrupted: ask macOS which password it
                                                // accepts before showing one (off the UI thread; needs SSH).
                                                if (g_password_busy.exchange(true)) { send_password_result(L"get", false, "A password change is in progress."); return S_OK; }
                                                const std::string root = wsm::core::resolve_wsm_root();
                                                std::thread([hwnd, root] {
                                                    auto* result = new PasswordResult{};
                                                    result->get = true;
                                                    wake_runtime();
                                                    std::string error, password;
                                                    if (wsm::runtime::reconcile_runtime_password(root, error) &&
                                                        wsm::runtime::read_runtime_password(root, password, error)) {
                                                        result->ok = true; result->error = password;
                                                    } else {
                                                        result->ok = false; result->error = error;
                                                    }
                                                    if (!PostMessageW(hwnd, kPasswordResult, 0, reinterpret_cast<LPARAM>(result))) delete result;
                                                }).detach();
                                                return S_OK;
                                            }
                                            if (message == L"runtime-password:get") {
                                                std::string password, error;
                                                bool ok = !g_password_busy && wsm::runtime::read_runtime_password(wsm::core::resolve_wsm_root(), password, error);
                                                if (g_password_busy) error = "A password change is in progress.";
                                                send_password_result(L"get", ok, ok ? password : error);
                                                return S_OK;
                                            }
                                            const std::wstring prefix = L"runtime-password:set:";
                                            if (message.rfind(prefix, 0) == 0) {
                                                std::wstring proposed = message.substr(prefix.size());
                                                std::string password;
                                                for (wchar_t c : proposed) {
                                                    if (c < 32 || c > 126) { send_password_result(L"set", false, "Use standard printable characters without line breaks."); return S_OK; }
                                                    password.push_back(static_cast<char>(c));
                                                }
                                                if (g_password_busy.exchange(true)) { send_password_result(L"set", false, "A password change is already in progress."); return S_OK; }
                                                const std::string root = wsm::core::resolve_wsm_root();
                                                std::thread([hwnd, root, password] {
                                                    auto* result = new PasswordResult{};
                                                    try {
                                                        wake_runtime();
                                                        result->ok = wsm::runtime::change_runtime_password(root, password, result->error);
                                                    } catch (...) {
                                                        result->ok = false;
                                                        result->error = "The password change stopped unexpectedly. Check the runtime and any pending password file before retrying.";
                                                    }
                                                    if (!PostMessageW(hwnd, kPasswordResult, 0, reinterpret_cast<LPARAM>(result))) delete result;
                                                }).detach();
                                                return S_OK;
                                            }
                                        } else if (raw_message) CoTaskMemFree(raw_message);
                                        ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> a2;
                                        ComPtr<ICoreWebView2ObjectCollectionView> objs;
                                        if (FAILED(ComPtr<ICoreWebView2WebMessageReceivedEventArgs>(args).As(&a2)) ||
                                            FAILED(a2->get_AdditionalObjects(&objs)) || !objs) return S_OK;
                                        UINT32 n = 0;
                                        objs->get_Count(&n);
                                        for (UINT32 i = 0; i < n; ++i) {
                                            ComPtr<IUnknown> o;
                                            ComPtr<ICoreWebView2File> file;
                                            LPWSTR path = nullptr;
                                            if (FAILED(objs->GetValueAtIndex(i, &o)) || FAILED(o.As(&file)) ||
                                                FAILED(file->get_Path(&path)) || !path) continue;
                                            std::wstring json = L"{\"installPath\":\"";
                                            for (const wchar_t* c = path; *c; ++c) {
                                                if (*c == L'\\' || *c == L'"') json += L'\\';
                                                json += *c;
                                            }
                                            json += L"\"}";
                                            CoTaskMemFree(path);
                                            if (g_webview) g_webview->PostWebMessageAsJson(json.c_str());
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);
                            g_webview->Navigate(url.c_str());
                            return S_OK;
                        }
                    ).Get()
                );
                return S_OK;
            }
        ).Get()
    );

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_webview.Reset();
    g_controller.Reset();
    CoUninitialize();
    return 0;
}
