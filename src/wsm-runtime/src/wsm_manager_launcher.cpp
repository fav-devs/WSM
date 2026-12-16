// WsmManager.exe: the entry point of the WSM Manager (Start menu, desktop shortcut, tray, toasts, updater).
//
// The Manager itself is the native WinUI 3 app in <bin>\winui\WsmManagerWinUI.exe (src/wsm-manager-winui). This
// small Win32 program has no window of its own. It
//   - starts wsmd when it isn't running, and restarts it while the Manager is open if it vanishes (watchdog);
//   - keeps one Manager per WSM root: a second start brings the open Manager to the front;
//   - passes the WSM root (WSM_ROOT) and the startup switches to the app: --settings, --setup, --snapshots
//     (= --page Snapshots: the Mac page, Snapshots section), --page <name> (any page, former page or "Page/section"
//     the app's NavMap.cs knows), --screenshot <file.png>;
//   - closes the app when it is asked to close (wsmd's tray "Quit" posts WM_CLOSE to WsmManager.exe's windows).
// The runtime and full-session passwords are handled by the app through wsm_manager_bridge.dll, never here.
// The app follows the Windows light/dark theme itself. The old switches --winui / --webview, the WSM_MANAGER_UI
// variable and <root>\runtime\config\manager-ui are ignored: there is only one Manager now.
// When the app is missing or can't start, a native error says how to repair WSM. There is no other UI to fall back to.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include "wsm/manager_window.hpp"
#include "wsm/paths.hpp"
#include "wsm/wsmd_instance.hpp"

#include <cwchar>
#include <filesystem>
#include <string>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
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

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().wstring();
}

// A wsmd.exe process exists (it may still be starting and not listen yet): don't start a second one.
bool wsmd_process_exists() {
    if (wsm::runtime::wsmd_running(wsm::core::resolve_wsm_root())) return true;   // holds the mutex from its first instruction
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, L"wsmd.exe") == 0;
    CloseHandle(snap);
    return found;
}

void ensure_wsmd_running() {
    if (is_wsmd_listening()) return;
    if (wsmd_process_exists()) {                                        // starting up: give it the same time to bind
        for (int i = 0; i < 40 && !is_wsmd_listening(); ++i) Sleep(80);
        return;
    }
    std::wstring wsmd_path = exe_dir() + L"\\wsmd.exe";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // Above normal from its first instruction (wsmd also sets it itself): under 100 % CPU from QEMU its API and
    // window bridge must keep answering.
    if (CreateProcessW(wsmd_path.c_str(), nullptr, nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | ABOVE_NORMAL_PRIORITY_CLASS, nullptr, exe_dir().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        for (int i = 0; i < 40; ++i) {
            Sleep(80);
            if (is_wsmd_listening()) break;
        }
    }
}

// Watchdog: while the Manager is open, a wsmd that isn't there (it crashed, e.g. inside a vendor graphics driver,
// or the first start failed) is started again, at most 3 times per minute. The macOS runtime (QEMU) keeps running
// without wsmd, but the windows and input bridge are wsmd's. The app (src/wsm-manager-winui/LifecycleHost.cs)
// supervises wsmd too, with backoff and a "didn't start" banner; both check for a running wsmd.exe first.
void wsmd_watchdog_tick() {
    static ULONGLONG recent[3] = {0, 0, 0};
    static int next = 0;
    if (is_wsmd_listening() || wsmd_process_exists()) return;
    const ULONGLONG now = GetTickCount64();
    if (recent[next] != 0 && now - recent[next] < 60000) return;   // 3 restarts already within a minute
    recent[next] = now; next = (next + 1) % 3;
    ensure_wsmd_running();
}

void show_error(const std::wstring& text) {
    MessageBoxW(nullptr, text.c_str(), L"WSM", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

// One Manager per WSM root. The name holds a hash of the root, so two portable copies don't block each other.
HANDLE claim_single_instance(const std::string& root) {
    std::string key = root;
    for (char& c : key) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    unsigned long long h = 1469598103934665603ull;                     // FNV-1a
    for (unsigned char c : key) { h ^= c; h *= 1099511628211ull; }
    const std::wstring name = L"Local\\WSM.Manager." + std::to_wstring(h);
    HANDLE mutex = CreateMutexW(nullptr, TRUE, name.c_str());
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(mutex); return nullptr; }
    return mutex ? mutex : INVALID_HANDLE_VALUE;                       // INVALID: no mutex, run anyway
}

// A second start: bring the open Manager to the front (it may still be starting: wait a little for its window).
void activate_running_manager() {
    for (int i = 0; i < 30; ++i) {
        if (HWND w = wsm::runtime::find_manager_window()) {
            if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
            return;
        }
        Sleep(100);
    }
}

std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"') out.append(slashes * 2 + 1, L'\\');
        else out.append(slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

// The app's command line: our switches, translated. Unknown arguments are dropped.
std::wstring app_arguments() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring out;
    for (int i = 1; argv && i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--settings" || a == L"--setup") out += L" " + a;
        else if (a == L"--snapshots") out += L" --page Snapshots";
        else if ((a == L"--page" || a == L"--screenshot") && i + 1 < argc) out += L" " + a + L" " + quote_arg(argv[++i]);
        // --winui, --webview and anything else: ignored.
    }
    if (argv) LocalFree(argv);
    return out;
}

// Hidden top-level window: wsmd's tray "Quit" (and Windows at log-off) close WsmManager.exe through its windows.
// Closing it closes the app's window too; the job object ends the app if that doesn't happen in time.
HWND g_app_window_owner = nullptr;
DWORD g_app_pid = 0;
LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLOSE) {
        EnumWindows([](HWND w, LPARAM pid) -> BOOL {
            DWORD owner = 0;
            GetWindowThreadProcessId(w, &owner);
            if (owner == static_cast<DWORD>(pid)) PostMessageW(w, WM_CLOSE, 0, 0);
            return TRUE;
        }, static_cast<LPARAM>(g_app_pid));
        SetTimer(hwnd, 1, 2500, nullptr);                              // then give up waiting and exit
        return 0;
    }
    if (msg == WM_TIMER && wParam == 1) { DestroyWindow(hwnd); return 0; }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const std::string root = wsm::core::resolve_wsm_root();
    HANDLE instance = claim_single_instance(root);
    if (!instance) { activate_running_manager(); return 0; }

    ensure_wsmd_running();

    const std::wstring dir = exe_dir() + L"\\winui";
    const std::wstring exe = dir + L"\\WsmManagerWinUI.exe";
    if (!std::filesystem::exists(exe)) {
        show_error(L"WSM Manager is missing from this installation:\n" + exe +
                   L"\n\nRun the WSM installer again and choose to update or repair it. Your macOS runtime, Mac apps and "
                   L"settings are kept.");
        return 2;
    }

    // The app resolves the WSM root like wsm::core::resolve_wsm_root; pass ours so both agree.
    SetEnvironmentVariableW(L"WSM_ROOT", utf8_to_wide(root).c_str());

    // The app lives in a job that ends it if this launcher ends (or is ended by the tray's Quit). What the app itself
    // starts (Windows Terminal, Explorer, ...) silently breaks away and stays.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) { CloseHandle(job); job = nullptr; }
    }

    std::wstring cmd = L"\"" + exe + L"\"" + app_arguments();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // The app above normal too, so it stays responsive while macOS uses every core (what it starts, like Terminal or
    // Explorer, still gets normal priority from Windows).
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | ABOVE_NORMAL_PRIORITY_CLASS, nullptr, dir.c_str(), &si, &pi)) {
        const DWORD err = GetLastError();
        show_error(L"WSM Manager couldn't be started (Windows error " + std::to_wstring(err) + L").\n" + exe +
                   L"\n\nRun the WSM installer again and choose to update or repair it.");
        return 3;
    }
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = nullptr; }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    AllowSetForegroundWindow(pi.dwProcessId);
    g_app_pid = pi.dwProcessId;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"WsmManagerLauncher";
    RegisterClassExW(&wc);
    g_app_window_owner = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"WSM Manager launcher", WS_POPUP,
                                         0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);

    const ULONGLONG started = GetTickCount64();
    ULONGLONG last_tick = started;
    bool quit = false;
    while (!quit) {
        const DWORD r = MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, 1000, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) break;                                  // the app closed
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = true; break; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (GetTickCount64() - last_tick >= 5000) { last_tick = GetTickCount64(); wsmd_watchdog_tick(); }
    }

    DWORD code = 0;
    if (!quit) {
        GetExitCodeProcess(pi.hProcess, &code);
        // Died while starting (a broken or partial install, a missing Windows App SDK file): say so instead of vanishing.
        if (code != 0 && GetTickCount64() - started < 4000) {
            wchar_t hex[16] = {};
            swprintf(hex, 16, L"0x%08lX", static_cast<unsigned long>(code));
            show_error(std::wstring(L"WSM Manager stopped while starting (exit code ") + hex +
                       L").\n\nRun the WSM installer again and choose to update or repair it. If it keeps happening, "
                       L"report it with the logs in " + utf8_to_wide(root) + L"\\logs.");
        }
    }
    CloseHandle(pi.hProcess);
    if (g_app_window_owner && IsWindow(g_app_window_owner)) DestroyWindow(g_app_window_owner);
    if (job) CloseHandle(job);                                          // ends the app if it is still open
    if (instance != INVALID_HANDLE_VALUE) { ReleaseMutex(instance); CloseHandle(instance); }
    return static_cast<int>(code);
}
