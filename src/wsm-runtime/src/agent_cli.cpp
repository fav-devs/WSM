// UNTESTED ON WINDOWS: written without one. Every decision it makes comes from the unit-tested headers
// (mac_shell.hpp, agent_policy.hpp, mcp_server.hpp); what is here is plumbing. See agent_cli.hpp.
#include "agent_cli.hpp"

#include "wsm/agent_policy.hpp"
#include "wsm/mac_shell.hpp"
#include "wsm/mcp_server.hpp"
#include "wsm/notify_rules.hpp"
#include "wsm/paths.hpp"
#include "wsm/sim_cli.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/terminal_profile_win.hpp"

#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace wsm::agentcli {
namespace fs = std::filesystem;
namespace ms = wsm::runtime::macshell;
namespace ag = wsm::runtime::agent;
namespace mcp = wsm::runtime::mcp;
namespace mj = wsm::runtime::mj;

// ------------------------------------------------------------------ text and the console

static std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
static std::string narrow(const std::wstring& w) { return wsm::runtime::terminal::utf8(w); }
static std::string acp_to_utf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return narrow(w);
}
static bool is_console(DWORD which) {
    HANDLE h = GetStdHandle(which);
    DWORD mode = 0;
    return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
}
// UTF-8 text to stdout/stderr: WriteConsoleW on a console (any code page), the bytes into a pipe or file.
static void write_to(DWORD which, const std::string& s) {
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE || s.empty()) return;
    DWORD mode = 0, n = 0;
    if (GetConsoleMode(h, &mode)) {
        const std::wstring w = widen(s);
        WriteConsoleW(h, w.data(), static_cast<DWORD>(w.size()), &n, nullptr);
    } else {
        WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &n, nullptr);
    }
}
static void out(const std::string& s) { write_to(STD_OUTPUT_HANDLE, s); }
static void err(const std::string& s) { write_to(STD_ERROR_HANDLE, s); }

// ------------------------------------------------------------------ where things are

struct Ctx {
    DaemonCall call = nullptr;
    fs::path root, exe, log_file, policy_file;
    ms::Target target;
    std::wstring ssh;   // ssh.exe
};

static std::wstring find_ssh() {
    wchar_t buf[MAX_PATH * 2];
    std::error_code ec;
    if (GetSystemDirectoryW(buf, MAX_PATH)) {
        const fs::path p = fs::path(buf) / L"OpenSSH" / L"ssh.exe";
        if (fs::exists(p, ec)) return p.wstring();
    }
    if (GetWindowsDirectoryW(buf, MAX_PATH)) {   // a 32-bit process sees SysWOW64 as System32
        const fs::path p = fs::path(buf) / L"Sysnative" / L"OpenSSH" / L"ssh.exe";
        if (fs::exists(p, ec)) return p.wstring();
    }
    const DWORD n = SearchPathW(nullptr, L"ssh.exe", nullptr, MAX_PATH * 2, buf, nullptr);
    return n > 0 && n < MAX_PATH * 2 ? std::wstring(buf, n) : std::wstring();
}

static Ctx make_ctx(DaemonCall call) {
    Ctx c;
    c.call = call;
    const std::string root_acp = wsm::core::resolve_wsm_root();
    c.root = fs::path(widen(acp_to_utf8(root_acp)));
    const std::string root = narrow(c.root.wstring());
    c.target.port = wsm::runtime::runtime_ssh_port(root_acp);
    c.target.key = root + "\\runtime\\config\\guest\\id_ed25519";
    c.target.known_hosts = root + "\\runtime\\config\\guest\\known_hosts";
    c.log_file = c.root / L"runtime" / L"logs" / L"agent-activity.jsonl";
    c.policy_file = c.root / L"runtime" / L"config" / L"agent.json";
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    c.exe = fs::path(std::wstring(buf, n));
    c.ssh = find_ssh();
    return c;
}

static void record(const Ctx& c, const std::string& tool, const std::string& summary, bool ok, int64_t t0) {
    ag::Activity a;
    a.t = t0;
    a.via = "cli";
    a.tool = tool;
    a.summary = summary;
    a.ok = ok;
    a.ms = ag::now_ms() - t0;
    ag::append_activity(c.log_file, a);
}

// ------------------------------------------------------------------ processes

// Every ssh we start dies with us (an MCP client that kills `wsm mcp` must not leave sessions behind).
static HANDLE job() {
    static HANDLE j = [] {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (h) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof info);
        }
        return h;
    }();
    return j;
}

static BOOL WINAPI ignore_ctrl(DWORD) { return TRUE; }   // Ctrl+C goes to ssh (same console); wsm waits for its exit code

static std::wstring ssh_command_line(const Ctx& c, const std::vector<std::string>& args) {
    return widen(ms::win_quote(narrow(c.ssh)) + " " + ms::win_command_line(args));
}

static bool have_ssh(const Ctx& c) {
    if (!c.ssh.empty()) return true;
    err("wsm: the OpenSSH client is missing. Add it in Settings > System > Optional features > OpenSSH Client.\n");
    return false;
}

// ssh on this console, with our stdin/stdout/stderr. Returns its exit code (255: no connection).
static int run_attached(const Ctx& c, const std::vector<std::string>& args) {
    if (!have_ssh(c)) return ms::kNoMac;
    std::wstring cmd = ssh_command_line(c, args);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    for (HANDLE h : {si.hStdInput, si.hStdOutput, si.hStdError})
        if (h && h != INVALID_HANDLE_VALUE) SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        err("wsm: could not start ssh (error " + std::to_string(GetLastError()) + ")\n");
        return ms::kNoMac;
    }
    if (job()) AssignProcessToJobObject(job(), pi.hProcess);
    SetConsoleCtrlHandler(ignore_ctrl, TRUE);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = ms::kNoMac;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    SetConsoleCtrlHandler(ignore_ctrl, FALSE);
    return static_cast<int>(code);
}

// While a command is attached, tell the daemon every 30 s: macOS must not be paused as idle under it.
struct KeepAwake {
    std::atomic<bool> done{false};
    std::thread t;
    explicit KeepAwake(const Ctx& c) : t([this, &c] {
        for (int tick = 0; !done.load(); ++tick) {
            std::string body;
            if (tick % 300 == 0) c.call("POST", "/api/vm/busy", "", body);
            Sleep(100);
        }
    }) {}
    ~KeepAwake() { done.store(true); t.join(); }
};

// ssh with pipes: input on its stdin, both outputs captured (beginning and end kept), killed after timeout_s.
static mcp::RunResult run_captured(const Ctx& c, const std::vector<std::string>& args, const std::string& input, int timeout_s, size_t max_each) {
    mcp::RunResult r;
    if (c.ssh.empty()) { r.error = "The OpenSSH client is missing on Windows (Settings > System > Optional features)."; return r; }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
        for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w}) if (h) CloseHandle(h);
        r.error = "could not create pipes";
        return r;
    }
    for (HANDLE h : {in_w, out_r, err_r}) SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
    // Only these three are inherited: never the MCP client's own pipes.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> attr_buf(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    HANDLE inherit[3] = {in_r, out_w, err_w};
    const bool have_list = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                           UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_w;
    if (have_list) si.lpAttributeList = attrs;
    std::wstring cmd = ssh_command_line(c, args);
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | (have_list ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr,
                                   reinterpret_cast<STARTUPINFOW*>(&si), &pi);
    if (have_list) DeleteProcThreadAttributeList(attrs);
    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(in_w); CloseHandle(out_r); CloseHandle(err_r);
        r.error = "could not start ssh (error " + std::to_string(GetLastError()) + ")";
        return r;
    }
    if (job()) AssignProcessToJobObject(job(), pi.hProcess);
    r.started = true;
    mcp::OutputCap oc(max_each), ec(max_each);
    auto reader = [](HANDLE h, mcp::OutputCap* cap) {
        char buf[16384];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof buf, &n, nullptr) && n > 0) cap->add(buf, n);
    };
    std::thread t_out(reader, out_r, &oc), t_err(reader, err_r, &ec);
    std::thread t_in([in_w, input] {
        size_t off = 0;
        while (off < input.size()) {
            DWORD n = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(input.size() - off, 1 << 20));
            if (!WriteFile(in_w, input.data() + off, chunk, &n, nullptr) || n == 0) break;
            off += n;
        }
        CloseHandle(in_w);   // EOF for the Mac command
    });
    const DWORD wait_ms = timeout_s > 0 ? static_cast<DWORD>(timeout_s) * 1000u : INFINITE;
    if (WaitForSingleObject(pi.hProcess, wait_ms) == WAIT_TIMEOUT) {
        r.timed_out = true;
        TerminateProcess(pi.hProcess, ms::kTimeout);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = ms::kNoMac;
    GetExitCodeProcess(pi.hProcess, &code);
    r.exit_code = r.timed_out ? ms::kTimeout : static_cast<int>(code);
    t_in.join();
    t_out.join();
    t_err.join();
    CloseHandle(out_r);
    CloseHandle(err_r);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    r.out = oc.text();
    r.err = ec.text();
    r.out_cut = oc.cut();
    r.err_cut = ec.cut();
    return r;
}

// ------------------------------------------------------------------ the runtime

static std::string json_error(const std::string& body) {
    mj::Value v;
    return mj::parse(body, v) && v.is_obj() ? v.str("error") : std::string();
}

enum class Ready { Yes, NoDaemon, NotRunning, Failed, Timeout };
static int exit_for(Ready r) {
    switch (r) {
        case Ready::Yes: return ms::kOk;
        case Ready::NoDaemon: return ms::kNoDaemon;
        case Ready::NotRunning: return ms::kNotRunning;
        case Ready::Timeout: return ms::kTimeout;
        case Ready::Failed: return ms::kFailed;
    }
    return ms::kFailed;
}

static bool get_status(const Ctx& c, ms::VmStatus& st, bool& daemon_up) {
    std::string body;
    const int code = c.call("GET", "/api/vm/status", "", body);
    daemon_up = code != 0;
    if (code != 200) return false;
    st = ms::parse_status(body);
    return st.ok;
}

static bool ssh_probe(const Ctx& c) {
    const auto r = run_captured(c, ms::ssh_args(c.target, false, true, "true", 5), "", 15, 4096);
    return r.started && !r.timed_out && r.exit_code == 0;
}

enum class StartMode { Never, Wake, Start };   // what may be done to a Mac that isn't running
// Until macOS takes commands: wakes or starts it as allowed, then waits (and checks ssh after a start).
// wait_stopped: a shut-down Mac is waited for (someone else may start it) instead of refused.
static Ready ensure_ready(const Ctx& c, StartMode mode, int timeout_s, bool chatty, std::string& why, bool wait_stopped = false) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(timeout_s) * 1000ull;
    bool acted = false, said = false;
    for (;;) {
        ms::VmStatus st;
        bool up = false;
        if (!get_status(c, st, up)) {
            why = up ? "WSM's background service gave no status." : "WSM isn't running. Start WSM (or wsmd.exe) first.";
            return up ? Ready::Failed : Ready::NoDaemon;
        }
        std::string w;
        const ms::Step step = ms::next_step(st, w);
        if (step == ms::Step::Ready) {
            if (!acted || ssh_probe(c)) return Ready::Yes;
        } else if (step == ms::Step::Fail) {
            why = w;
            return Ready::NotRunning;
        } else if (step == ms::Step::Start && !acted) {
            const bool paused = st.state == "paused";
            const bool may = mode == StartMode::Start || (mode == StartMode::Wake && paused);
            if (!may && !wait_stopped) {
                why = paused ? "macOS is resting. Wake it with `wsm wake`." : "macOS is shut down. Start it with `wsm start`.";
                return Ready::NotRunning;
            }
            if (may) {
                if (chatty) err(paused ? "Waking macOS...\n" : "Starting macOS...\n");
                std::string body;
                const int code = c.call("POST", "/api/vm/start", "", body);
                if (code == 0) { why = "WSM isn't running."; return Ready::NoDaemon; }
                if (code != 200) {
                    why = "macOS could not start: " + (json_error(body).empty() ? std::string("unknown error") : json_error(body));
                    return Ready::Failed;
                }
                acted = said = true;
            }
        } else {
            if (chatty && !said) { err("Waiting for macOS...\n"); said = true; }
            acted = true;
        }
        if (GetTickCount64() >= end) { why = "macOS was not ready within " + std::to_string(timeout_s) + " s."; return Ready::Timeout; }
        Sleep(1000);
    }
}

// ------------------------------------------------------------------ verbs

static std::string cwd_utf8() {
    wchar_t buf[32768];
    const DWORD n = GetCurrentDirectoryW(32768, buf);
    return n > 0 && n < 32768 ? narrow(std::wstring(buf, n)) : std::string();
}
static std::vector<ms::EnvVar> env_from_wsmenv() {
    wchar_t buf[32768];
    const DWORD n = GetEnvironmentVariableW(L"WSMENV", buf, 32768);
    if (n == 0 || n >= 32768) return {};
    return ms::wsmenv(narrow(std::wstring(buf, n)), [](const std::string& name) -> std::optional<std::string> {
        static wchar_t v[32768];
        const DWORD k = GetEnvironmentVariableW(widen(name).c_str(), v, 32768);
        if (k == 0 || k >= 32768) return std::nullopt;
        return narrow(std::wstring(v, k));
    }, "wsm");
}
static int parse_int(const std::string& s, int lo, int hi, int def) {
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    return end && *end == 0 && !s.empty() && v >= lo && v <= hi ? static_cast<int>(v) : def;
}

// wsm [shell] / wsm exec / wsm -- / wsm -e
static int cmd_run(const Ctx& c, const std::vector<std::string>& a, bool shell) {
    ms::Request r;
    r.shell = shell;
    r.win_cwd = cwd_utf8();
    r.env = env_from_wsmenv();
    int tty = -1;   // -1 auto
    bool no_start = false;
    size_t i = 0;
    for (; i < a.size(); ++i) {
        const std::string& x = a[i];
        if (x == "--cd" && i + 1 < a.size()) r.cd = a[++i];
        else if (x == "--home" || x == "--no-cd" || x == "~") r.home = true;
        else if (x == "--tty" || x == "-t") tty = 1;
        else if (x == "--no-tty" || x == "-T") tty = 0;
        else if (x == "--no-start") no_start = true;
        else if (!shell && (x == "-c" || x == "--command") && i + 1 < a.size()) { r.script = a[++i]; ++i; break; }
        else if (x == "--" || x == "-e" || x == "--exec") { ++i; break; }
        else if (!x.empty() && x[0] == '-') { err("wsm: unknown option " + x + " (wsm --help)\n"); return ms::kUsage; }
        else break;
    }
    if (!shell) {
        if (r.script.empty()) r.argv.assign(a.begin() + static_cast<long>(i), a.end());
        else if (i < a.size()) { err("wsm exec: -c takes one shell line and nothing after it\n"); return ms::kUsage; }
        if (r.script.empty() && r.argv.empty()) { err("usage: wsm exec [--cd DIR] [--home] [--tty|--no-tty] (-c LINE | [--] COMMAND [ARG...])\n"); return ms::kUsage; }
    } else if (i < a.size()) {
        err("wsm shell: unexpected " + a[i] + " (to run a command: wsm -- COMMAND)\n");
        return ms::kUsage;
    }
    if (!r.cd.empty()) r.home = false;
    std::string why;
    const Ready rd = ensure_ready(c, no_start ? StartMode::Never : StartMode::Start, 300, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm: " + why + "\n"); return exit_for(rd); }
    const bool consoles = is_console(STD_INPUT_HANDLE) && is_console(STD_OUTPUT_HANDLE);
    const bool use_tty = tty == 1 || (tty == -1 && consoles && (shell || is_console(STD_INPUT_HANDLE)));
    const std::string remote = ms::remote_command(r);
    if (shell) {
        const KeepAwake awake(c);
        return run_attached(c, ms::ssh_args(c.target, use_tty, true, remote));
    }
    const int64_t t0 = ag::now_ms();
    int rc;
    {
        const KeepAwake awake(c);
        rc = run_attached(c, ms::ssh_args(c.target, use_tty, true, remote));
    }
    record(c, "exec", r.script.empty() ? ms::join_args(r.argv) : r.script, rc == 0, t0);
    return rc;
}

// wsm path [-m|-w] PATH
static int cmd_path(const std::vector<std::string>& a) {
    int dir = 0;   // 0 auto, 1 to the Mac, 2 to Windows
    std::string p;
    for (const auto& x : a) {
        if (x == "-m" || x == "-u" || x == "--mac") dir = 1;
        else if (x == "-w" || x == "--windows") dir = 2;
        else if (p.empty()) p = x;
        else { err("usage: wsm path [-m|-w] PATH\n"); return ms::kUsage; }
    }
    if (p.empty()) { err("usage: wsm path [-m|-w] PATH\n"); return ms::kUsage; }
    const bool mac_like = p[0] == '/' || p[0] == '~';
    if (dir == 2 || (dir == 0 && mac_like)) {
        std::string w;
        if (!ms::to_windows_path(p, "wsm", w)) { err("wsm path: " + p + " is not on a Windows drive shared with the Mac\n"); return ms::kFailed; }
        out(w + "\n");
        return ms::kOk;
    }
    // A Windows path, relative ones from the current folder.
    wchar_t buf[32768];
    const DWORD n = GetFullPathNameW(widen(p).c_str(), 32768, buf, nullptr);
    const std::string full = n > 0 && n < 32768 ? narrow(std::wstring(buf, n)) : p;
    const std::string m = ms::to_mac_path(full, "wsm");
    if (m.empty()) { err("wsm path: " + full + " is not on a drive shared with the Mac\n"); return ms::kFailed; }
    out(m + "\n");
    return ms::kOk;
}

static void print_status(const Ctx& c, bool json) {
    ms::VmStatus st;
    bool up = false;
    get_status(c, st, up);
    if (json) out(ms::status_json(st, c.target.port) + "\n");
    else out(ms::status_text(st) + "\n");
}

// wsm start|stop|sleep|wake|status|wait
static int cmd_power(const Ctx& c, const std::string& verb, const std::vector<std::string>& a) {
    bool json = false, no_wait = false, start = false;
    int timeout = 300;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--json") json = true;
        else if (a[i] == "--no-wait") no_wait = true;
        else if (a[i] == "--start") start = true;
        else if (a[i] == "--timeout" && i + 1 < a.size()) {
            timeout = parse_int(a[++i], 1, 86400, -1);
            if (timeout < 0) { err("wsm " + verb + ": --timeout takes seconds\n"); return ms::kUsage; }
        } else { err("wsm " + verb + ": unknown option " + a[i] + "\n"); return ms::kUsage; }
    }
    auto fail_json = [&](int code, const std::string& why) {
        if (json) out("{\"ok\":false,\"error\":" + mj::quote(ms::utf8_clean(why)) + ",\"exit_code\":" + std::to_string(code) + "}\n");
        else err("wsm " + verb + ": " + why + "\n");
        return code;
    };
    const int64_t t0 = ag::now_ms();
    if (verb == "status") {
        ms::VmStatus st;
        bool up = false;
        if (!get_status(c, st, up)) return fail_json(up ? ms::kFailed : ms::kNoDaemon, up ? "no status" : "WSM isn't running");
        if (json) out(ms::status_json(st, c.target.port) + "\n");
        else out(ms::status_text(st) + "\n");
        return ms::ready(st) ? ms::kOk : ms::kNotRunning;
    }
    if (verb == "sleep" || verb == "stop") {
        std::string body;
        const int code = c.call("POST", verb == "sleep" ? "/api/vm/sleep" : "/api/vm/stop", "", body);
        if (code == 0) return fail_json(ms::kNoDaemon, "WSM isn't running");
        mj::Value v;
        const bool ok = code == 200 && mj::parse(body, v) && v.boolean("ok", false);
        record(c, verb, verb == "sleep" ? "rest the Mac" : "shut the Mac down", ok, t0);
        if (!ok) return fail_json(ms::kFailed, json_error(body).empty() ? "it did not work" : json_error(body));
        if (json) print_status(c, true);
        else out(verb == "sleep" ? "macOS is resting.\n" : "macOS is shut down.\n");
        return ms::kOk;
    }
    // start, wake, wait
    std::string why;
    Ready rd;
    if (no_wait && verb != "wait") {
        std::string body;
        const int code = c.call("POST", "/api/vm/start", "", body);
        rd = code == 0 ? Ready::NoDaemon : code == 200 ? Ready::Yes : Ready::Failed;
        if (rd == Ready::Failed) why = json_error(body);
        if (rd == Ready::NoDaemon) why = "WSM isn't running";
    } else {
        const StartMode mode = verb == "start" || (verb == "wait" && start) ? StartMode::Start : verb == "wake" ? StartMode::Wake : StartMode::Never;
        rd = ensure_ready(c, mode, timeout, !json && is_console(STD_ERROR_HANDLE), why, verb == "wait");
    }
    if (verb != "wait") record(c, verb, verb == "start" ? "start the Mac" : "wake the Mac", rd == Ready::Yes, t0);
    if (rd != Ready::Yes) return fail_json(exit_for(rd), why);
    if (json) print_status(c, true);
    else out("macOS is ready.\n");
    return ms::kOk;
}

static int cmd_terminal(const Ctx& c, const std::vector<std::string>& a) {
    const std::string sub = a.empty() ? "status" : a[0];
    namespace term = wsm::runtime::terminal;
    std::error_code ec;
    const fs::path optout = term::optout_path(c.root);
    const fs::path wsm_exe = c.exe.parent_path() / L"wsm.exe";
    if (sub == "install") {
        std::string e;
        if (!term::install(wsm_exe, e)) { err("wsm terminal: " + e + "\n"); return ms::kFailed; }
        fs::remove(optout, ec);
        out("Added \"macOS\" to Windows Terminal (new tab menu). It also opens with: wt -p macOS\n");
        return ms::kOk;
    }
    if (sub == "remove") {
        std::string e;
        if (!term::remove(e)) { err("wsm terminal: " + e + "\n"); return ms::kFailed; }
        fs::create_directories(optout.parent_path(), ec);
        std::ofstream(optout) << "removed by `wsm terminal remove`; `wsm terminal install` brings it back\n";
        out("Removed the macOS profile from Windows Terminal. WSM won't add it again until `wsm terminal install`.\n");
        return ms::kOk;
    }
    if (sub == "status") {
        const std::string s = term::state(wsm_exe);
        out("Windows Terminal profile: " + std::string(s == "current" ? "installed" : s == "stale" ? "installed (out of date: wsm terminal install)" : "not installed") +
            (fs::exists(optout, ec) ? " (turned off)" : "") + "\n" + narrow(term::fragment_path().wstring()) + "\n");
        return s == "current" ? ms::kOk : ms::kFailed;
    }
    err("usage: wsm terminal install|remove|status\n");
    return ms::kUsage;
}

static int cmd_ssh_forget(const Ctx& c) {
    std::error_code ec;
    fs::remove(fs::path(widen(c.target.known_hosts)), ec);
    out(ec ? "Nothing to forget.\n" : "Forgot the Mac's ssh host key; the next connection learns it again.\n");
    return ms::kOk;
}

// wsm ui tree|click|type|key ...: `wsmg ui` on the Mac, output as it comes.
static int cmd_ui(const Ctx& c, const std::vector<std::string>& a) {
    if (a.empty()) { err("usage: wsm ui tree|click|type|key ARGS   (wsm --help)\n"); return ms::kUsage; }
    std::vector<std::string> args = a;
    std::string input;
    const bool typing = a[0] == "type";
    // `wsm ui type` with no text reads it from a pipe.
    if (typing && a.size() == 1 && !is_console(STD_INPUT_HANDLE)) {
        std::string s;
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, sizeof buf, &n, nullptr) && n > 0 && s.size() < 1 << 20) s.append(buf, n);
        input = s;
        args.push_back("--stdin");
    }
    std::string why;
    const Ready rd = ensure_ready(c, StartMode::Wake, 120, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm: " + why + "\n"); return exit_for(rd); }
    const int64_t t0 = ag::now_ms();
    const std::string remote = std::string(mcp::wsmg()) + " ui " + ms::join_args(args);
    int rc;
    if (input.empty()) {
        rc = run_attached(c, ms::ssh_args(c.target, false, true, remote));
    } else {
        auto r = run_captured(c, ms::ssh_args(c.target, false, true, remote), input, 120, 1 << 20);
        out(r.out);
        err(r.err.empty() ? r.error : r.err);
        rc = r.started ? r.exit_code : ms::kNoMac;
    }
    // Typed text is not logged (it may be a password).
    std::string summary = typing ? "type" : ms::join_args(a);
    if (typing && a.size() > 1) summary = "type " + std::to_string(a.back().size()) + " bytes";
    record(c, "ui " + a[0], summary, rc == 0, t0);
    return rc;
}

// wsm screenshot [--app B] [--max PX] [--out FILE] [--json]
static int cmd_screenshot(const Ctx& c, const std::vector<std::string>& a) {
    std::string app, outfile;
    int max = 1568;
    bool json = false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--app" && i + 1 < a.size()) app = a[++i];
        else if (a[i] == "--max" && i + 1 < a.size()) { max = parse_int(a[++i], 200, 4096, -1); if (max < 0) { err("wsm screenshot: --max is 200..4096\n"); return ms::kUsage; } }
        else if ((a[i] == "--out" || a[i] == "-o") && i + 1 < a.size()) outfile = a[++i];
        else if (a[i] == "--json") json = true;
        else { err("usage: wsm screenshot [--app BUNDLE] [--max PX] [--out FILE.png] [--json]\n"); return ms::kUsage; }
    }
    if (outfile.empty()) {
        char name[64];
        const std::time_t t = std::time(nullptr);
        std::tm tmv{};
        localtime_s(&tmv, &t);
        std::strftime(name, sizeof name, "mac-screenshot-%Y%m%d-%H%M%S.png", &tmv);
        outfile = name;
    }
    std::string why;
    const Ready rd = ensure_ready(c, StartMode::Wake, 120, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm: " + why + "\n"); return exit_for(rd); }
    const int64_t t0 = ag::now_ms();
    std::string remote = std::string(mcp::wsmg()) + " ui screenshot --base64 --max " + std::to_string(max);
    if (!app.empty()) remote += " --app " + ms::sh_quote(app);
    auto r = run_captured(c, ms::ssh_args(c.target, false, true, remote), "", 60, 64u << 20);
    mj::Value v;
    std::string png;
    const bool ok = r.started && !r.timed_out && r.exit_code == 0 && !r.out_cut && mj::parse(r.out.substr(0, r.out.find_last_not_of("\r\n") + 1), v) &&
                    v.is_obj() && wsm::runtime::nt::b64_decode_strict(v.str("png_b64"), png) && !png.empty();
    record(c, "screenshot", app.empty() ? "screen" : app, ok, t0);
    if (!ok) {
        err("wsm screenshot: " + (r.err.empty() ? (r.error.empty() ? std::string("failed") : r.error) : r.err) + (r.err.empty() ? "\n" : ""));
        return r.started && r.exit_code != 0 ? r.exit_code : ms::kFailed;
    }
    const fs::path dest = fs::absolute(fs::path(widen(outfile)));
    {
        std::ofstream f(dest, std::ios::binary | std::ios::trunc);
        if (!f || !f.write(png.data(), static_cast<std::streamsize>(png.size()))) { err("wsm screenshot: cannot write " + outfile + "\n"); return ms::kFailed; }
    }
    if (json) {
        std::string geo = "{\"file\":" + mj::quote(narrow(dest.wstring()));
        for (const auto& [k, val] : v.o) if (k != "png_b64") geo += "," + mj::quote(k) + ":" + mcp::dump(val);
        out(geo + "}\n");
    } else {
        out(narrow(dest.wstring()) + "\n");
    }
    return ms::kOk;
}

// ------------------------------------------------------------------ wsm sim (docs/ios-simulator.md)

namespace sc = wsm::runtime::simcli;

static std::string read_stdin_all(size_t max) {
    std::string s;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, sizeof buf, &n, nullptr) && n > 0 && s.size() < max) s.append(buf, n);
    return s;
}

// fps: frames_rendered of the desktop mirror, sampled every interval for N seconds (optionally while the
// simulator scrolls).
static int sim_fps(const Ctx& c, const sc::Plan& p) {
    auto sample = [&](sc::Sample& s, bool& active, std::string& why) {
        std::string body;
        const int code = c.call("GET", "/api/desktop", "", body);
        if (code == 0) { why = "WSM isn't running."; return ms::kNoDaemon; }
        if (code != 200 || !sc::parse_desktop(body, active, s)) { why = "WSM's background service gave no desktop status."; return ms::kFailed; }
        if (!active) {
            why = "the desktop mirror is not open. fps counts the frames it renders on Windows: open it with `wsm desktop`, then try again.";
            return ms::kFailed;
        }
        return ms::kOk;
    };
    sc::Sample s;
    bool active = false;
    std::string why;
    int rc = sample(s, active, why);
    if (rc) { err("wsm sim fps: " + why + "\n"); return rc; }
    const int64_t t0 = ag::now_ms();
    std::thread scroller;
    std::atomic<int> scroll_rc{0};
    std::string scroll_err;
    if (!p.scroll.empty()) {
        const Ready rd = ensure_ready(c, StartMode::Wake, 120, is_console(STD_ERROR_HANDLE), why);
        if (rd != Ready::Yes) { err("wsm: " + why + "\n"); return exit_for(rd); }
        const std::string remote = sc::remote_command(sc::scroll_args(p));
        scroller = std::thread([&c, remote, &p, &scroll_rc, &scroll_err] {
            const auto r = run_captured(c, ms::ssh_args(c.target, false, true, remote), "", p.seconds + 120, 1 << 16);
            scroll_rc = r.started ? (r.timed_out ? ms::kTimeout : r.exit_code) : ms::kNoMac;
            scroll_err = r.err.empty() ? r.error : r.err;
        });
        Sleep(sc::kScrollLeadMs);
    }
    if (!p.json && is_console(STD_ERROR_HANDLE))
        err("Sampling the desktop mirror for " + std::to_string(p.seconds) + " s" + (p.scroll.empty() ? "" : " while scrolling " + p.scroll) + "...\n");
    std::vector<sc::Sample> v;
    const auto start = std::chrono::steady_clock::now();
    const auto ms_since = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
    for (int i = 0; rc == ms::kOk; ++i) {
        const double due = static_cast<double>(i) * p.interval_ms;
        const double now = ms_since();
        if (due > now) Sleep(static_cast<DWORD>(due - now));
        rc = sample(s, active, why);
        s.t_ms = ms_since();
        if (rc == ms::kOk) v.push_back(s);
        if (s.t_ms >= p.seconds * 1000.0) break;
    }
    if (scroller.joinable()) scroller.join();
    if (rc) { err("wsm sim fps: " + why + "\n"); return rc; }
    const sc::FpsStats st = sc::fps_stats(v);
    record(c, "sim fps", p.summary, st.ok && scroll_rc == 0, t0);
    if (!st.ok) { err("wsm sim fps: " + st.error + "\n"); return ms::kFailed; }
    out(p.json ? sc::fps_json(st, p.interval_ms) + "\n" : sc::fps_text(st));
    if (scroll_rc != 0) {
        err("wsm sim fps: the scrolling failed (exit " + std::to_string(scroll_rc.load()) + "): " + scroll_err + (scroll_err.empty() || scroll_err.back() != '\n' ? "\n" : ""));
        return scroll_rc;
    }
    return ms::kOk;
}

// wsm sim ...: `wsmg sim` on the Mac, its output and exit code as they come; screenshot is written on Windows.
static int cmd_sim(const Ctx& c, const std::vector<std::string>& a) {
    sc::Plan p;
    std::string e;
    if (!a.empty() && (a[0] == "help" || a[0] == "--help" || a[0] == "-h")) { out(sc::usage()); return ms::kOk; }
    if (!sc::parse(a, !is_console(STD_INPUT_HANDLE), p, e)) { err(e); return ms::kUsage; }
    if (p.kind == sc::Kind::Fps) return sim_fps(c, p);
    std::string input;
    if (p.read_stdin) {
        input = read_stdin_all(1 << 20);
        if (input.empty()) { err("wsm sim type: nothing on stdin\n"); return ms::kUsage; }
    }
    std::string why;
    const Ready rd = ensure_ready(c, StartMode::Wake, 120, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm: " + why + "\n"); return exit_for(rd); }
    const int64_t t0 = ag::now_ms();
    const std::string remote = sc::remote_command(p.args);
    int rc;
    if (p.kind == sc::Kind::Screenshot) {
        auto r = run_captured(c, ms::ssh_args(c.target, false, true, remote), "", 90, 64u << 20);
        mj::Value v;
        std::string png;
        const bool ok = r.started && !r.timed_out && r.exit_code == 0 && !r.out_cut &&
                        mj::parse(r.out.substr(0, r.out.find_last_not_of("\r\n") + 1), v) && v.is_obj() &&
                        wsm::runtime::nt::b64_decode_strict(v.str("png_b64"), png) && !png.empty();
        record(c, "sim screenshot", p.summary, ok, t0);
        if (!ok) {
            err(r.err.empty() ? "wsm sim screenshot: " + (r.error.empty() ? std::string("failed") : r.error) + "\n" : r.err);
            return r.started && r.exit_code != 0 ? r.exit_code : ms::kFailed;
        }
        std::string outfile = p.out_file;
        if (outfile.empty()) {
            char name[64];
            const std::time_t t = std::time(nullptr);
            std::tm tmv{};
            localtime_s(&tmv, &t);
            std::strftime(name, sizeof name, "sim-screenshot-%Y%m%d-%H%M%S.png", &tmv);
            outfile = name;
        }
        const fs::path dest = fs::absolute(fs::path(widen(outfile)));
        {
            std::ofstream f(dest, std::ios::binary | std::ios::trunc);
            if (!f || !f.write(png.data(), static_cast<std::streamsize>(png.size()))) { err("wsm sim screenshot: cannot write " + outfile + "\n"); return ms::kFailed; }
        }
        std::string j = "{\"ok\":true,\"file\":" + mj::quote(narrow(dest.wstring()));
        for (const auto& [k, val] : v.o) if (k != "png_b64" && k != "ok") j += "," + mj::quote(k) + ":" + mcp::dump(val);
        out(j + "}\n");
        return ms::kOk;
    }
    if (input.empty()) {
        rc = run_attached(c, ms::ssh_args(c.target, false, true, remote));
    } else {
        auto r = run_captured(c, ms::ssh_args(c.target, false, true, remote), input, 120, 1 << 20);
        out(r.out);
        err(r.err.empty() ? (r.error.empty() ? std::string() : r.error + "\n") : r.err);
        rc = r.started ? r.exit_code : ms::kNoMac;
    }
    record(c, "sim " + a[0], p.summary, rc == 0, t0);
    return rc;
}

// wsm agent log|status|allow|deny|mcp-command
static int cmd_agent(const Ctx& c, const std::vector<std::string>& a) {
    const std::string sub = a.empty() ? "status" : a[0];
    if (sub == "mcp-command") { out(ag::mcp_add_command(narrow((c.exe.parent_path() / L"wsm.exe").wstring())) + "\n"); return ms::kOk; }
    if (sub == "log") {
        size_t n = 20;
        bool json = false;
        for (size_t i = 1; i < a.size(); ++i) {
            if (a[i] == "--json") json = true;
            else if ((a[i] == "-n" || a[i] == "--count") && i + 1 < a.size()) n = static_cast<size_t>(parse_int(a[++i], 1, 10000, 20));
        }
        const auto items = ag::recent_activity(c.log_file, n);
        if (json) { out(ag::activity_json(items) + "\n"); return ms::kOk; }
        if (items.empty()) out("No agent activity yet.\n");
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            char when[32] = "?";
            const std::time_t t = static_cast<std::time_t>(it->t / 1000);
            std::tm tmv{};
            if (localtime_s(&tmv, &t) == 0) std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tmv);
            out(std::string(when) + "  " + (it->ok ? "ok  " : "FAIL") + "  " + it->via + (it->client.empty() ? "" : "/" + it->client) + "  " + it->tool + "  " +
                it->summary + "\n");
        }
        return ms::kOk;
    }
    ag::Policy p = ag::load_policy(c.policy_file);
    if (sub == "allow" || sub == "deny") {
        if (a.size() != 2 || !ag::known_permission(a[1])) {
            std::string keys;
            for (const auto& perm : ag::permissions()) keys += std::string(keys.empty() ? "" : ", ") + perm.key;
            err("usage: wsm agent allow|deny <" + keys + ">\n");
            return ms::kUsage;
        }
        p.set(a[1], sub == "allow");
        if (!ag::save_policy(c.policy_file, p)) { err("wsm agent: cannot write " + narrow(c.policy_file.wstring()) + "\n"); return ms::kFailed; }
    } else if (sub != "status") {
        err("usage: wsm agent status|allow|deny|log|mcp-command\n");
        return ms::kUsage;
    }
    if (a.size() > 1 && a.back() == "--json") { out(ag::policy_json(p) + "\n"); return ms::kOk; }
    for (const auto& perm : ag::permissions())
        out(std::string(p.get(perm.key) ? "  on   " : "  off  ") + perm.key + std::string(perm.key ? 12 - std::min<size_t>(12, std::strlen(perm.key)) : 0, ' ') + perm.title + "\n");
    return ms::kOk;
}

// ------------------------------------------------------------------ wsm mcp

class WinBackend : public mcp::Backend {
public:
    explicit WinBackend(const Ctx& c) : c_(c) {}
    ag::Policy policy() override { return ag::load_policy(c_.policy_file); }
    std::string status() override {
        std::string body;
        return c_.call("GET", "/api/vm/status", "", body) == 200 ? body : std::string();
    }
    bool ensure_ready(bool may_start, int timeout_s, std::string& why) override {
        // A resting Mac is always woken (resting is invisible to the user); starting needs the power switch.
        const Ready r = agentcli::ensure_ready(c_, may_start ? StartMode::Start : StartMode::Wake, timeout_s, false, why);
        if (r == Ready::NotRunning && !may_start && why.find("shut down") != std::string::npos)
            why = "macOS is shut down. Ask the user to start it in WSM, or to allow agents to start it (Developer > Agents).";
        return r == Ready::Yes;
    }
    bool power(const std::string& action, std::string& message) override {
        if (action == "start" || action == "wake") {
            const Ready r = agentcli::ensure_ready(c_, action == "start" ? StartMode::Start : StartMode::Wake, 300, false, message);
            if (r == Ready::Yes) message = "macOS is ready.";
            return r == Ready::Yes;
        }
        std::string body;
        const int code = c_.call("POST", action == "sleep" ? "/api/vm/sleep" : "/api/vm/stop", "", body);
        mj::Value v;
        const bool ok = code == 200 && mj::parse(body, v) && v.boolean("ok", false);
        message = ok ? (action == "sleep" ? "macOS is resting." : "macOS is shut down.") : code == 0 ? "WSM isn't running." : json_error(body);
        return ok;
    }
    mcp::RunResult run(const std::string& remote, const std::string& input, int timeout_s, size_t max_each) override {
        return run_captured(c_, ms::ssh_args(c_.target, false, true, remote), input, timeout_s, max_each);
    }
    bool snapshots(const std::string& action, const std::string& name, std::string& json, std::string& message) override {
        std::string body;
        if (action == "list") {
            const int code = c_.call("GET", "/api/snapshots", "", body);
            if (code != 200) { message = code == 0 ? "WSM isn't running." : json_error(body); return false; }
            mj::Value v;
            if (!mj::parse(body, v) || !v.is_obj() || !v.get("points")) { message = "unreadable answer"; return false; }
            json = mcp::dump(*v.get("points"));
            return true;
        }
        const int code = c_.call("POST", "/api/snapshots", "{\"action\":\"create\",\"name\":" + mj::quote(ms::utf8_clean(name.empty() ? "agent" : name)) +
                                 ",\"notes\":\"taken by an agent\"}", body);
        if (code == 202 || code == 200) { message = "Taking a snapshot now; it runs in the background (see mac_snapshots list)."; return true; }
        message = code == 0 ? "WSM isn't running." : json_error(body).empty() ? "It did not work." : json_error(body);
        return false;
    }
    void record(const ag::Activity& a) override { ag::append_activity(c_.log_file, a); }

private:
    const Ctx& c_;
};

static std::string version_string() {
    return "0.1.0";
}

static int cmd_mcp(const Ctx& c) {
    // stdout carries only protocol lines; everything else goes to stderr.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    WinBackend backend(c);
    mcp::Server server(backend, version_string());
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::string reply = server.handle(line);
        if (reply.empty()) continue;
        std::fwrite(reply.data(), 1, reply.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
    return ms::kOk;
}

// ------------------------------------------------------------------ dispatch

const char* usage_text() {
    return "The Mac's command line (docs/mac-shell.md):\n"
           "  wsm                     A macOS shell in the Mac folder of this Windows folder (C:\\src -> ~/Windows/C/src)\n"
           "  wsm shell [--home] [--cd DIR]\n"
           "  wsm -- COMMAND [ARG...] Run one command on the Mac; its output and exit code are wsm's (also: wsm exec ...)\n"
           "  wsm exec [--cd DIR] [--home] [--tty|--no-tty] [--no-start] (-c LINE | [--] COMMAND [ARG...])\n"
           "                          WSMENV=NAME[/p|/l]:... passes Windows variables (like WSLENV)\n"
           "  wsm path [-m|-w] PATH   C:\\x <-> /Users/wsm/Windows/C/x\n"
           "  wsm start|wake|wait [--timeout S] [--no-wait] [--json]   wsm sleep|stop [--json]   wsm status [--json]\n"
           "                          exit codes: 0 ok, 1 failed, 2 usage, 3 Mac not running, 5 WSM not running, 124 timeout,\n"
           "                          255 no connection; exec returns the Mac command's own\n"
           "  wsm terminal install|remove|status   The \"macOS\" profile in Windows Terminal\n"
           "  wsm ssh-forget          Forget the Mac's ssh host key (after reinstalling macOS)\n"
           "For AI agents (docs/agents.md):\n"
           "  wsm mcp                 MCP server on stdin/stdout:  claude mcp add wsm -- wsm mcp\n"
           "  wsm screenshot [--app BUNDLE] [--max PX] [--out FILE.png] [--json]\n"
           "  wsm ui tree [--app B] [--depth N] | click (--id ID | --at X,Y) [--right] [--double] | type TEXT | key COMBO\n"
           "  wsm sim list|boot|tap|swipe|scroll|type|home|screenshot|geometry|fps ...   The iOS Simulator (wsm sim help;\n"
           "                          docs/ios-simulator.md)\n"
           "  wsm agent status|allow|deny PERMISSION|log [-n N] [--json]|mcp-command\n";
}

bool dispatch(DaemonCall call, int& exit_code) {
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wargv) return false;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(narrow(wargv[i]));
    LocalFree(wargv);
    const std::string verb = args.empty() ? "shell" : args[0];
    static const char* const ours[] = {"shell", "exec", "--", "-e", "--exec", "path", "start", "stop", "sleep", "wake", "status", "wait",
                                       "terminal", "ssh-forget", "mcp", "ui", "screenshot", "sim", "agent", "--cd", "--home", "~"};
    bool mine = false;
    for (const char* o : ours) if (verb == o) mine = true;
    if (!mine) return false;
    const Ctx c = make_ctx(call);
    const std::vector<std::string> rest(args.empty() ? args.begin() : args.begin() + 1, args.end());
    if (verb == "shell") exit_code = cmd_run(c, rest, true);
    else if (verb == "--cd" || verb == "--home" || verb == "~") exit_code = cmd_run(c, args, true);   // wsm --cd X / wsm ~ (like wsl ~)
    else if (verb == "exec") exit_code = cmd_run(c, rest, false);
    else if (verb == "--" || verb == "-e" || verb == "--exec") exit_code = cmd_run(c, args, false);
    else if (verb == "path") exit_code = cmd_path(rest);
    else if (verb == "terminal") exit_code = cmd_terminal(c, rest);
    else if (verb == "ssh-forget") exit_code = cmd_ssh_forget(c);
    else if (verb == "mcp") exit_code = cmd_mcp(c);
    else if (verb == "ui") exit_code = cmd_ui(c, rest);
    else if (verb == "screenshot") exit_code = cmd_screenshot(c, rest);
    else if (verb == "sim") exit_code = cmd_sim(c, rest);
    else if (verb == "agent") exit_code = cmd_agent(c, rest);
    else exit_code = cmd_power(c, verb, rest);
    return true;
}

}  // namespace wsm::agentcli
