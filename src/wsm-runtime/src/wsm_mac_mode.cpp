// wsm-macmode.exe: Mac Mode (docs/mac-mode.md). One program, two roles.
//
//   wsm-macmode.exe                         the SHELL of the Mac account (per-user Winlogon\Shell, set by
//                                           scripts/Install-MacMode.ps1). No Explorer, no taskbar, no Start, no tray,
//                                           no Run keys or Startup folder (Explorer runs those, and it never starts).
//                                           It starts wsmd, starts macOS, opens the Mac display full screen, and stays
//                                           behind it as the session's only window. Ctrl+Alt+Shift+M: menu.
//                                           Ctrl+Alt+Shift+Q: sign out now (macOS shuts down cleanly first).
//   wsm-macmode.exe services trim           run as SYSTEM by the task "\WSM\Mac Mode - trim services" (at the Mac
//                                           account's logon, and by the shell): stops the optional services of the
//                                           list, after saving their states in services-state.json
//   wsm-macmode.exe services restore [--wait-signed-out S]
//                                           SYSTEM, task "\WSM\Mac Mode - restore services" (at boot, at any sign-out,
//                                           and by the shell before it signs out): puts exactly those states back once
//                                           the Mac account is no longer signed in
//   wsm-macmode.exe services plan [--config FILE] | status [--out FILE]
//                                           what trim would do / what is saved (the installer prints it); both only read
//
// The SYSTEM tasks run the copy in %ProgramFiles%\WSM\MacMode (writable by administrators only), never the one in the
// WSM folder the Mac account may write to. The service lists are in %ProgramData%\WSM\MacMode\config.json (admin-only).
// Protected services (mac_mode.hpp) are never touched, whatever the lists say. Defender is never touched.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "wsm/desktop_input.hpp"
#include "wsm/mac_mode.hpp"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")

namespace fs = std::filesystem;
namespace mm = wsm::macmode;

namespace {

constexpr uint16_t kApiPort = 17421;
const wchar_t* kTrimTask = L"\\WSM\\Mac Mode - trim services";
const wchar_t* kRestoreTask = L"\\WSM\\Mac Mode - restore services";

// ---------------------------------------------------------------- small helpers
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
fs::path known_folder(REFKNOWNFOLDERID id, const wchar_t* fallback) {
    PWSTR p = nullptr;
    fs::path out = fallback;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}
fs::path program_data_dir() { return known_folder(FOLDERID_ProgramData, L"C:\\ProgramData") / L"WSM" / L"MacMode"; }
std::string now_iso() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &t);
    char b[32];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

std::mutex g_log_mu;
fs::path g_log_file;
void log(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log_file.empty()) return;
    std::error_code ec;
    if (fs::exists(g_log_file, ec) && fs::file_size(g_log_file, ec) > (2u << 20)) fs::rename(g_log_file, fs::path(g_log_file).concat(L".old"), ec);
    std::ofstream(g_log_file, std::ios::app) << now_iso() << " " << line << "\n";
}

bool load_config(mm::Config& c, std::string& err, const fs::path& override_file = {}) {
    const fs::path p = override_file.empty() ? program_data_dir() / L"config.json" : override_file;
    const std::string text = read_text(p);
    if (text.empty()) { err = "Mac Mode is not installed (" + narrow(p.wstring()) + " is missing)"; return false; }
    return mm::parse_config(text, c, err);
}

// The start of the POST /api/desktop body (without the closing brace). "exclusive" and "mac_mode" ask for the
// exclusive-fullscreen / independent-flip presenter of desktop_window.cpp (`wsm desktop --exclusive`, docs/mac-mode.md
// section B); a wsmd without that presenter ignores both keys and opens the borderless full-screen window.
std::string display_request(const mm::Config& cfg) {
    const bool excl = cfg.presenter == "exclusive";
    return std::string("{\"action\":\"open\",\"scale\":\"") + cfg.scale + "\",\"borderless\":true,\"exclusive\":" +
           (excl ? "true" : "false") + ",\"mac_mode\":true";
}

// Starts a program without a window and (optionally) waits for it. Used for schtasks.exe.
DWORD run_hidden(std::wstring cmdline, DWORD wait_ms) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return GetLastError();
    DWORD code = 0;
    if (wait_ms) {
        WaitForSingleObject(pi.hProcess, wait_ms);
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}
fs::path system32() { return known_folder(FOLDERID_System, L"C:\\Windows\\System32"); }
// The installer lets the Mac account run (not change) the two SYSTEM tasks.
void run_task(const wchar_t* task) {
    const DWORD rc = run_hidden(L"\"" + (system32() / L"schtasks.exe").wstring() + L"\" /run /tn \"" + task + L"\"", 15000);
    log("schtasks /run " + narrow(task) + " -> " + std::to_string(rc));
}

// =============================================================== services (SYSTEM)

struct Scm {
    SC_HANDLE h = nullptr;
    explicit Scm(DWORD access) { h = OpenSCManagerW(nullptr, nullptr, access); }
    ~Scm() { if (h) CloseServiceHandle(h); }
};

std::vector<mm::ServiceInfo> list_services(SC_HANDLE scm) {
    std::vector<mm::ServiceInfo> out;
    DWORD need = 0, count = 0, resume = 0;
    EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, nullptr, 0, &need, &count, &resume, nullptr);
    std::vector<uint8_t> buf(need + 4096);
    resume = 0;
    if (!EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buf.data(), static_cast<DWORD>(buf.size()),
                               &need, &count, &resume, nullptr))
        return out;
    auto* e = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
    for (DWORD i = 0; i < count; ++i) {
        mm::ServiceInfo s;
        s.name = narrow(e[i].lpServiceName);
        s.running = e[i].ServiceStatusProcess.dwCurrentState != SERVICE_STOPPED;
        s.is_driver = (e[i].ServiceStatusProcess.dwServiceType & (SERVICE_KERNEL_DRIVER | SERVICE_FILE_SYSTEM_DRIVER)) != 0;
        SC_HANDLE svc = OpenServiceW(scm, e[i].lpServiceName, SERVICE_QUERY_CONFIG);
        if (!svc) continue;
        DWORD n = 0;
        QueryServiceConfigW(svc, nullptr, 0, &n);
        std::vector<uint8_t> cb(n + 64);
        if (QueryServiceConfigW(svc, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data()), static_cast<DWORD>(cb.size()), &n))
            s.start_type = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data())->dwStartType;
        SERVICE_DELAYED_AUTO_START_INFO d{};
        if (QueryServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, reinterpret_cast<LPBYTE>(&d), sizeof(d), &n))
            s.delayed_auto = d.fDelayedAutostart != FALSE;
        CloseServiceHandle(svc);
        out.push_back(s);
    }
    return out;
}

bool write_atomic(const fs::path& p, const std::string& text) {
    const fs::path tmp = fs::path(p).concat(L".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!(f << text)) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// The Mac account has a session (any state: active, disconnected).
bool account_signed_in(const std::string& account) {
    WTS_SESSION_INFOW* s = nullptr;
    DWORD n = 0;
    bool found = false;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &s, &n)) return false;
    for (DWORD i = 0; i < n && !found; ++i) {
        LPWSTR user = nullptr;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, s[i].SessionId, WTSUserName, &user, &bytes) && user) {
            found = mm::lower_eq(narrow(user), account);
            WTSFreeMemory(user);
        }
    }
    WTSFreeMemory(s);
    return found;
}

std::string describe_start(uint32_t t, bool delayed) {
    switch (t) {
    case mm::kStartAuto: return delayed ? "automatic (delayed)" : "automatic";
    case mm::kStartDemand: return "manual";
    case mm::kStartDisabled: return "disabled";
    case mm::kStartBoot: return "boot";
    case mm::kStartSystem: return "system";
    }
    return "?";
}

int services_main(const std::vector<std::wstring>& args) {
    const fs::path dir = program_data_dir();
    std::error_code ec;
    const std::wstring cmd = args.size() > 2 ? args[2] : L"";
    fs::path out_file, config_file;
    int wait_s = 0;
    for (size_t i = 3; i < args.size(); ++i) {
        if (args[i] == L"--out" && i + 1 < args.size()) out_file = args[++i];
        else if (args[i] == L"--wait-signed-out" && i + 1 < args.size()) wait_s = std::clamp(_wtoi(args[++i].c_str()), 0, 3600);
        else if (args[i] == L"--config" && i + 1 < args.size()) config_file = args[++i];   // plan only (installer -DryRun)
    }
    // plan and status only read: they create nothing (Install-MacMode.ps1 -DryRun runs plan with a config of its own).
    const bool changes = cmd == L"trim" || cmd == L"restore";
    if (changes) {
        fs::create_directories(dir, ec);
        g_log_file = dir / L"services.log";
    }
    if (cmd != L"plan") config_file.clear();   // trim and restore use the admin-only config, never a file named here
    std::string report;
    auto say = [&](const std::string& l) { report += l + "\n"; };
    auto finish = [&](int rc) {
        if (!out_file.empty()) std::ofstream(out_file, std::ios::trunc) << report;
        else if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            DWORD w = 0;
            WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), report.data(), static_cast<DWORD>(report.size()), &w, nullptr);
        }
        return rc;
    };

    mm::Config cfg;
    std::string err;
    if (!load_config(cfg, err, config_file)) { say("error: " + err); if (changes) log("services " + narrow(cmd) + ": " + err); return finish(2); }
    const fs::path state_file = dir / L"services-state.json";

    // One trim or restore at a time (logon task, boot task, sign-out event and the shell may overlap).
    HANDLE mutex = changes ? CreateMutexW(nullptr, FALSE, L"Global\\WSM.MacMode.Services") : nullptr;
    if (mutex) WaitForSingleObject(mutex, 120000);
    struct Release { HANDLE h; ~Release() { if (h) { ReleaseMutex(h); CloseHandle(h); } } } release{mutex};

    if (cmd == L"plan" || cmd == L"status") {
        Scm scm(SC_MANAGER_ENUMERATE_SERVICE);
        if (!scm.h) { say("error: cannot open the service manager"); return finish(3); }
        const auto plan = mm::plan_trim(list_services(scm.h), cfg.services);
        say(std::string("Mac Mode services (mode: ") + cfg.services.mode + ")");
        for (const auto& d : plan)
            say("  " + std::string(d.kind == mm::Decision::Trim ? "STOP  " : "keep  ") + d.name + "  [" + mm::kind_name(d.kind) + "; now " +
                describe_start(d.prev_start, d.prev_delayed) + (d.was_running ? ", running" : ", stopped") + "]");
        if (cmd == L"status") {
            const std::string saved = read_text(state_file);
            say(saved.empty() ? "No saved state: nothing is trimmed now." : "Saved state (restored at sign-out or boot):\n" + saved);
        }
        return finish(0);
    }

    if (cmd == L"trim") {
        Scm scm(SC_MANAGER_ENUMERATE_SERVICE | SC_MANAGER_CONNECT);
        if (!scm.h) { log("trim: cannot open the service manager"); return finish(3); }
        mm::State prev;
        bool has_prev = false;
        if (const std::string text = read_text(state_file); !text.empty()) {
            if (!mm::parse_state(text, prev, err)) {
                // Never overwrite originals we cannot read: a person must look (docs/mac-mode.md#recovery).
                log("trim refused: services-state.json is unreadable (" + err + "); nothing changed");
                say("error: services-state.json is unreadable; nothing changed");
                return finish(4);
            }
            has_prev = true;
        }
        const auto plan = mm::plan_trim(list_services(scm.h), cfg.services);
        const mm::State st = mm::merge_trim(has_prev ? &prev : nullptr, plan, cfg.services.mode, now_iso());
        if (!write_atomic(state_file, mm::state_json(st))) { log("trim: cannot write services-state.json; nothing changed"); return finish(5); }
        int changed = 0;
        std::vector<SC_HANDLE> stopping;
        for (const auto& d : plan) {
            if (d.kind != mm::Decision::Trim) continue;
            SC_HANDLE svc = OpenServiceW(scm.h, widen(d.name).c_str(), SERVICE_CHANGE_CONFIG | SERVICE_STOP | SERVICE_QUERY_STATUS);
            if (!svc) { log("trim " + d.name + ": open failed " + std::to_string(GetLastError())); continue; }
            if (cfg.services.mode == "disable" && d.prev_start != mm::kStartDisabled &&
                !ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr))
                log("trim " + d.name + ": set disabled failed " + std::to_string(GetLastError()));
            SERVICE_STATUS ss{};
            if (d.was_running) {
                if (ControlService(svc, SERVICE_CONTROL_STOP, &ss)) { stopping.push_back(svc); svc = nullptr; }
                else log("trim " + d.name + ": stop failed " + std::to_string(GetLastError()) + " (left running)");
            }
            if (svc) CloseServiceHandle(svc);
            ++changed;
            log("trim " + d.name + " (was " + describe_start(d.prev_start, d.prev_delayed) + (d.was_running ? ", running)" : ")"));
        }
        // Give the stops up to 20 s together; a service that takes longer finishes on its own.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (SC_HANDLE svc : stopping) {
            SERVICE_STATUS ss{};
            while (QueryServiceStatus(svc, &ss) && ss.dwCurrentState != SERVICE_STOPPED && std::chrono::steady_clock::now() < until) Sleep(200);
            CloseServiceHandle(svc);
        }
        log("trim done: " + std::to_string(changed) + " services");
        say("trimmed " + std::to_string(changed) + " services");
        return finish(0);
    }

    if (cmd == L"restore") {
        // At the shell's request the Mac session is still ending: wait for it. At boot there is none. On another
        // account's sign-out the Mac account may still be signed in: then nothing happens (its own sign-out restores).
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(wait_s);
        while (account_signed_in(cfg.account)) {
            if (std::chrono::steady_clock::now() >= until) { log("restore skipped: " + cfg.account + " is still signed in"); return finish(0); }
            Sleep(1000);
        }
        const std::string text = read_text(state_file);
        if (text.empty()) { log("restore: nothing saved"); return finish(0); }
        mm::State st;
        if (!mm::parse_state(text, st, err)) { log("restore refused: services-state.json is unreadable (" + err + ")"); return finish(4); }
        Scm scm(SC_MANAGER_ENUMERATE_SERVICE | SC_MANAGER_CONNECT);
        if (!scm.h) { log("restore: cannot open the service manager"); return finish(3); }
        const auto actions = mm::plan_restore(st, list_services(scm.h));
        bool all_ok = true;
        for (const auto& a : actions) {
            SC_HANDLE svc = OpenServiceW(scm.h, widen(a.name).c_str(), SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_QUERY_STATUS);
            if (!svc) { log("restore " + a.name + ": open failed " + std::to_string(GetLastError())); all_ok = false; continue; }
            if (a.set_start) {
                if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, a.start_type, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
                    log("restore " + a.name + ": set start type failed " + std::to_string(GetLastError()));
                    all_ok = false;
                } else if (a.start_type == mm::kStartAuto) {
                    SERVICE_DELAYED_AUTO_START_INFO d{a.delayed_auto ? TRUE : FALSE};
                    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &d);
                }
            }
            if (a.start && !StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
                log("restore " + a.name + ": start failed " + std::to_string(GetLastError()) + " (its start type is back; it starts with Windows)");
            CloseServiceHandle(svc);
            log("restore " + a.name + " -> " + describe_start(a.start_type, a.delayed_auto) + (a.start ? ", started" : ""));
        }
        if (all_ok) { fs::remove(state_file, ec); log("restore done: " + std::to_string(actions.size()) + " services"); }
        else log("restore incomplete: services-state.json kept for the next try (boot or sign-out)");
        return finish(all_ok ? 0 : 6);
    }
    say("usage: wsm-macmode services trim | restore [--wait-signed-out S] | plan [--config FILE] | status [--out FILE]");
    return finish(2);
}

// =============================================================== the shell

std::string g_token;   // wsmd's access token (Authorization: Bearer), when this wsmd uses one

std::string read_token() {
    const fs::path p = known_folder(FOLDERID_LocalAppData, L"") / L"WSM" / L"api-token";
    std::string t = read_text(p);
    while (!t.empty() && (t.back() == '\r' || t.back() == '\n' || t.back() == ' ')) t.pop_back();
    if (t.size() != 64 || t.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return {};
    return t;
}

// One HTTP/1.1 request to wsmd on 127.0.0.1. Returns the status code (0 = no answer); body in *out.
int http(const std::string& method, const std::string& path, const std::string& body, std::string* out, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    DWORD to = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kApiPort);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return 0; }
    if (g_token.empty()) g_token = read_token();
    const std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n" +
                            (g_token.empty() ? std::string() : "Authorization: Bearer " + g_token + "\r\n") +
                            "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp;
    char buf[4096];
    int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
    closesocket(s);
    int code = 0;
    if (resp.rfind("HTTP/1.", 0) == 0 && resp.size() > 12) code = std::atoi(resp.c_str() + 9);
    if (code == 401) g_token = read_token();   // wsmd made a new token (it restarted): read it again next time
    if (out) { const auto p = resp.find("\r\n\r\n"); *out = p == std::string::npos ? std::string() : resp.substr(p + 4); }
    return code;
}

// Who listens on wsmd's port: 0 = nobody, else the process id.
DWORD api_port_owner() {
    ULONG size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<uint8_t> buf(size + 1024);
    size = static_cast<ULONG>(buf.size());
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return 0;
    auto* t = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < t->dwNumEntries; ++i)
        if (ntohs(static_cast<u_short>(t->table[i].dwLocalPort)) == kApiPort) return t->table[i].dwOwningPid;
    return 0;
}

std::string json_state(const std::string& body) {   // "state":"ready" -> ready
    const auto k = body.find("\"state\":\"");
    if (k == std::string::npos) return {};
    const auto e = body.find('"', k + 9);
    return e == std::string::npos ? std::string() : body.substr(k + 9, e - k - 9);
}

enum class End { None, SignOut, Restart, ShutDown };

struct Shell {
    mm::Config cfg;
    HWND hwnd = nullptr;
    HWND btn_back = nullptr, btn_start = nullptr, btn_signout = nullptr, btn_restart = nullptr, btn_shutdown = nullptr;
    std::mutex mu;
    std::wstring status = L"Starting\u2026", detail;
    std::atomic<bool> menu{false};          // the menu is showing (buttons visible)
    std::atomic<bool> ending{false};
    std::atomic<bool> windows_asked{false}; // Windows asked to end the session (WM_QUERYENDSESSION)
    std::atomic<bool> mac_running{false};
    std::thread worker;
    HANDLE wsmd_proc = nullptr;

    void set_status(const std::wstring& s, const std::wstring& d = L"") {
        { std::lock_guard<std::mutex> lk(mu); status = s; detail = d; }
        log("status: " + narrow(s) + (d.empty() ? "" : " (" + narrow(d) + ")"));
        if (hwnd) InvalidateRect(hwnd, nullptr, TRUE);
    }
    void show_menu(bool on) {
        menu = on;
        if (hwnd) PostMessageW(hwnd, WM_APP + 2, on ? 1 : 0, 0);
    }

    // ---- wsmd and the Mac
    bool start_wsmd(std::wstring& why) {
        if (const DWORD pid = api_port_owner()) {
            DWORD sid = 0, mine = 0;
            ProcessIdToSessionId(GetCurrentProcessId(), &mine);
            if (ProcessIdToSessionId(pid, &sid) && sid == mine) return true;   // ours (the shell was restarted)
            why = L"WSM is still running in another account that is signed in. Sign that account out (not just "
                  L"\"Switch user\"), then sign in to Mac again.";
            return false;
        }
        const fs::path bin = widen(cfg.bin_dir);
        const fs::path exe = bin / L"wsmd.exe";
        if (!fs::exists(exe)) { why = L"wsmd.exe was not found in " + bin.wstring() + L". Run Install-MacMode.ps1 -Repair."; return false; }
        // The environment of this session plus WSM_ROOT and WSM_MAC_MODE=1 (the VM size of Mac Mode, docs/mac-mode.md).
        std::wstring env;
        if (LPWCH block = GetEnvironmentStringsW()) {
            for (LPWCH p = block; *p; p += wcslen(p) + 1) {
                std::wstring v = p;
                if (_wcsnicmp(v.c_str(), L"WSM_ROOT=", 9) == 0 || _wcsnicmp(v.c_str(), L"WSM_MAC_MODE=", 13) == 0) continue;
                env += v;
                env.push_back(L'\0');
            }
            FreeEnvironmentStringsW(block);
        }
        env += L"WSM_ROOT=" + widen(cfg.wsm_root);
        env.push_back(L'\0');
        env += L"WSM_MAC_MODE=1";
        env.push_back(L'\0');
        env.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cl = L"\"" + exe.wstring() + L"\"";
        if (!CreateProcessW(exe.c_str(), cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(),
                            bin.c_str(), &si, &pi)) {
            why = L"wsmd.exe could not start (error " + std::to_wstring(GetLastError()) + L").";
            return false;
        }
        CloseHandle(pi.hThread);
        if (wsmd_proc) CloseHandle(wsmd_proc);
        wsmd_proc = pi.hProcess;
        for (int i = 0; i < 150; ++i) {
            if (http("GET", "/api/vm/status", "", nullptr, 2000)) return true;
            if (WaitForSingleObject(wsmd_proc, 200) == WAIT_OBJECT_0) { why = L"wsmd.exe stopped right after starting. See logs\\ in the WSM folder."; return false; }
        }
        why = L"wsmd.exe does not answer.";
        return false;
    }

    bool start_mac(std::wstring& why) {
        set_status(L"Starting macOS\u2026", L"This takes about a minute after a cold start.");
        std::string body;
        const int code = http("POST", "/api/vm/start", "{}", &body, 15 * 60 * 1000);
        if (code != 200) { why = L"macOS did not start: " + widen(body.empty() ? "no answer from wsmd" : body); return false; }
        mac_running = true;
        return true;
    }

    bool open_display() {
        const std::string req = display_request(cfg) + ",\"monitor\":null,\"modifiers\":\"windows\",\"capture_keys\":true,"
                                "\"guest_cursor\":false,\"match_resolution\":false,\"restart_for_profile\":true}";
        for (int i = 0; i < 30 && !ending; ++i) {
            std::string body;
            const int code = http("POST", "/api/desktop", req, &body, 60000);
            if (code == 200 || code == 202) return true;
            Sleep(2000);
        }
        return false;
    }

    // Clean macOS shutdown, at most cfg.shutdown_timeout_s. True when it is off.
    bool stop_mac() {
        set_status(L"Shutting down macOS\u2026", L"Save your work in the Mac if it asks. This can take up to " +
                                                     std::to_wstring(cfg.shutdown_timeout_s) + L" seconds.");
        std::atomic<bool> done{false};
        std::thread t([&] { http("POST", "/api/vm/stop", "{}", nullptr, cfg.shutdown_timeout_s * 1000); done = true; });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.shutdown_timeout_s);
        bool off = false;
        while (std::chrono::steady_clock::now() < until) {
            std::string body;
            const int code = http("GET", "/api/vm/status", "", &body, 3000);
            if (code == 0 || json_state(body) == "stopped") { off = true; break; }   // no wsmd: nothing runs a VM
            Sleep(1000);
        }
        t.detach();   // the request ends on its own (wsmd answers when the shutdown finishes or fails)
        if (off) mac_running = false;
        return off;
    }

    // Sign out / restart / shut down. The Mac shuts down first; if it does not within the time, the person decides.
    void end(End how) {
        if (ending.exchange(true)) return;
        show_menu(false);
        if (mac_running || http("GET", "/api/vm/status", "", nullptr, 2000)) {
            while (!stop_mac()) {
                const int r = MessageBoxW(hwnd,
                    L"macOS has not shut down yet.\n\nYes: keep waiting.\nNo: sign out anyway. Windows then closes the "
                    L"virtual machine; macOS checks its disk at the next start, and unsaved Mac work is lost.",
                    L"Mac Mode", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON1 | MB_SETFOREGROUND | MB_TOPMOST);
                if (r != IDYES) break;
            }
        }
        // The SYSTEM task restores the services as soon as this account is signed out (at the latest at the next boot).
        set_status(L"Signing out\u2026");
        run_task(kRestoreTask);
        ShutdownBlockReasonDestroy(hwnd);
        UINT flags = EWX_LOGOFF;
        if (how == End::Restart || how == End::ShutDown) {
            HANDLE tok = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
                TOKEN_PRIVILEGES tp{};
                tp.PrivilegeCount = 1;
                LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid);
                tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
                CloseHandle(tok);
            }
            flags = how == End::Restart ? EWX_REBOOT : EWX_POWEROFF;
        }
        log("ExitWindowsEx " + std::to_string(flags));
        if (!ExitWindowsEx(flags, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED)) {
            log("ExitWindowsEx failed " + std::to_string(GetLastError()) + "; signing out instead");
            ExitWindowsEx(EWX_LOGOFF, 0);
        }
    }

    void run() {
        set_status(L"Preparing Mac Mode\u2026");
        run_task(kTrimTask);   // also runs at logon; the second run changes nothing
        std::wstring why;
        if (!start_wsmd(why) || !start_mac(why)) {
            set_status(L"Mac Mode could not start macOS", why);
            show_menu(true);
            return;
        }
        set_status(L"Opening the Mac\u2026");
        if (!open_display()) set_status(L"The Mac display did not open", L"Use \"Back to the Mac\", or sign out.");
        else set_status(L"macOS is running", L"Ctrl+Alt+Shift+M: Mac Mode menu   \u2022   Ctrl+Alt+Shift+Q: shut down the Mac and sign out");
        // Watch: macOS shut down from inside (Apple menu > Shut Down) -> the menu. wsmd gone -> start it again.
        int stopped_polls = 0, wsmd_restarts = 0;
        while (!ending) {
            Sleep(2000);
            if (ending) break;
            std::string body;
            const int code = http("GET", "/api/vm/status", "", &body, 3000);
            if (code == 0) {
                if (wsmd_restarts++ < 3 && start_wsmd(why)) continue;
                set_status(L"WSM stopped", why);
                show_menu(true);
                return;
            }
            const std::string st = json_state(body);
            stopped_polls = st == "stopped" ? stopped_polls + 1 : 0;
            if (stopped_polls == 2 && mac_running) {
                mac_running = false;
                set_status(L"macOS has shut down", L"Start it again, or leave Mac Mode.");
                show_menu(true);
            }
        }
    }

    void restart_mac() {
        if (worker.joinable()) worker.join();
        show_menu(false);
        worker = std::thread([this] { run(); });
    }
};

Shell* g_shell = nullptr;
constexpr int kHotMenu = 1, kHotExit = 2;
enum { kIdBack = 100, kIdStart, kIdSignOut, kIdRestart, kIdShutDown };

LRESULT CALLBACK shell_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Shell* s = g_shell;
    switch (m) {
    case WM_CREATE: {
        auto mk = [&](const wchar_t* text, int id) {
            return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 10, 10, h,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        };
        s->btn_back = mk(L"Back to the Mac", kIdBack);
        s->btn_start = mk(L"Start macOS again", kIdStart);
        s->btn_signout = mk(L"Shut down the Mac and sign out", kIdSignOut);
        s->btn_restart = mk(L"Shut down the Mac and restart Windows", kIdRestart);
        s->btn_shutdown = mk(L"Shut down the Mac and turn off the PC", kIdShutDown);
        return 0;
    }
    case WM_SIZE: {
        const int W = LOWORD(l), H = HIWORD(l), bw = 420, bh = 44, gap = 12;
        int y = H / 2;
        for (HWND b : {s->btn_back, s->btn_start, s->btn_signout, s->btn_restart, s->btn_shutdown}) {
            MoveWindow(b, (W - bw) / 2, y, bw, bh, TRUE);
            y += bh + gap;
        }
        return 0;
    }
    case WM_APP + 2: {   // show / hide the menu
        const bool on = w != 0;
        ShowWindow(s->btn_back, on && s->mac_running ? SW_SHOW : SW_HIDE);
        ShowWindow(s->btn_start, on && !s->mac_running ? SW_SHOW : SW_HIDE);
        for (HWND b : {s->btn_signout, s->btn_restart, s->btn_shutdown}) ShowWindow(b, on ? SW_SHOW : SW_HIDE);
        if (on) {
            SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(h);
            SetFocus(s->mac_running ? s->btn_back : s->btn_start);
        } else {
            SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }
    case WM_HOTKEY:
        if (w == kHotMenu && !s->ending) s->show_menu(!s->menu);
        else if (w == kHotExit) std::thread([s] { s->end(End::SignOut); }).detach();
        return 0;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case kIdBack:
            s->show_menu(false);
            std::thread([s] { http("POST", "/api/desktop", display_request(s->cfg) + "}", nullptr, 30000); }).detach();
            break;
        case kIdStart: s->restart_mac(); break;
        case kIdSignOut: std::thread([s] { s->end(End::SignOut); }).detach(); break;
        case kIdRestart: std::thread([s] { s->end(End::Restart); }).detach(); break;
        case kIdShutDown: std::thread([s] { s->end(End::ShutDown); }).detach(); break;
        }
        return 0;
    case WM_QUERYENDSESSION:
        // Sign-out started elsewhere (Ctrl+Alt+Del > Sign out, Windows Update): hold it while macOS shuts down cleanly,
        // then sign out ourselves. Windows shows the reason and lets the person sign out anyway.
        if (s->ending) return TRUE;
        if (!s->windows_asked.exchange(true)) {
            ShutdownBlockReasonCreate(h, L"Shutting down macOS first\u2026");
            std::thread([s] { s->end(End::SignOut); }).detach();
        }
        return FALSE;
    case WM_ENDSESSION:
        return 0;
    case WM_CLOSE:
        return 0;            // the shell never closes on its own
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        SetBkMode(dc, TRANSPARENT);
        std::wstring st, de;
        { std::lock_guard<std::mutex> lk(s->mu); st = s->status; de = s->detail; }
        const int base = GetSystemMetrics(SM_CYSCREEN) / 40;
        HFONT big = CreateFontW(base * 2, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT small = CreateFontW(base, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        RECT t = r;
        t.top = r.bottom / 4;
        SelectObject(dc, big);
        SetTextColor(dc, RGB(235, 235, 235));
        DrawTextW(dc, L"Mac Mode", -1, &t, DT_CENTER | DT_SINGLELINE);
        t.top += base * 3;
        SelectObject(dc, small);
        DrawTextW(dc, st.c_str(), -1, &t, DT_CENTER | DT_SINGLELINE);
        t.top += base * 2;
        SetTextColor(dc, RGB(150, 150, 150));
        RECT d = t;
        d.left += r.right / 6; d.right -= r.right / 6;
        DrawTextW(dc, de.c_str(), -1, &d, DT_CENTER | DT_WORDBREAK);
        DeleteObject(big);
        DeleteObject(small);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    }
    return DefWindowProcW(h, m, w, l);
}

int shell_main(HINSTANCE inst) {
    // One shell per session.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\WSM.MacMode.Shell");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    const fs::path logdir = known_folder(FOLDERID_LocalAppData, L"C:\\") / L"WSM";
    std::error_code ec;
    fs::create_directories(logdir, ec);
    g_log_file = logdir / L"mac-mode.log";
    log("---- Mac Mode shell starts");
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Ask to be told about sign-out before other programs (wsmd must still be alive while we shut macOS down).
    SetProcessShutdownParameters(0x3FF, 0);

    static Shell shell;
    g_shell = &shell;
    std::string err;
    const bool cfg_ok = load_config(shell.cfg, err);

    WNDCLASSW wc{};
    wc.lpfnWndProc = shell_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"WSM.MacMode";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RegisterClassW(&wc);
    const int W = GetSystemMetrics(SM_CXVIRTUALSCREEN), H = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    shell.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Mac Mode", WS_POPUP | WS_VISIBLE, GetSystemMetrics(SM_XVIRTUALSCREEN),
                                 GetSystemMetrics(SM_YVIRTUALSCREEN), W, H, nullptr, nullptr, inst, nullptr);

    auto reg = [&](int id, const std::string& text) {
        const auto hk = wsm::runtime::desktop::parse_hotkey(text);
        if (!hk.valid || !RegisterHotKey(shell.hwnd, id, hk.mods | MOD_NOREPEAT, hk.vk)) log("hotkey " + text + " not registered");
    };
    if (cfg_ok) {
        reg(kHotMenu, shell.cfg.menu_hotkey);
        reg(kHotExit, shell.cfg.exit_hotkey);
        shell.worker = std::thread([] { g_shell->run(); });
    } else {
        shell.set_status(L"Mac Mode is not set up", widen(err) + L"  Sign out and use your normal account.");
        shell.show_menu(true);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(shell.hwnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    if (shell.worker.joinable()) shell.worker.detach();
    if (single) CloseHandle(single);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 0; argv && i < argc; ++i) args.emplace_back(argv[i]);
    if (argv) LocalFree(argv);
    if (args.size() >= 2 && args[1] == L"services") return services_main(args);
    return shell_main(inst);
}
