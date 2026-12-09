// wsmfs: browse and edit the macOS guest's files from Windows Explorer (no driver, no admin).
//   wsmfs mount [options]     register the "WSM Mac" folder and serve it until stopped
//   wsmfs unmount             ask the running provider to stop
//   wsmfs status              show whether it is running and its counters
//   wsmfs ls|stat|bench <guest path>   SFTP diagnostics against the guest
#include "provider.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsmfs/name_map.hpp"
#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <fstream>
#include <iostream>

using namespace wsmfs;
namespace fs = std::filesystem;

static std::wstring env(const wchar_t* n) { wchar_t b[32768]; DWORD k = GetEnvironmentVariableW(n, b, 32768); return k && k < 32768 ? std::wstring(b, k) : L""; }
static HANDLE g_stop = nullptr;
static BOOL WINAPI on_ctrl(DWORD) { if (g_stop) SetEvent(g_stop); return TRUE; }

struct Args { std::vector<std::wstring> pos; std::map<std::wstring, std::wstring> opt; bool flag(const std::wstring& k) const { return opt.count(k); } };
static Args parse(int argc, wchar_t** argv) {
    Args a;
    for (int i = 2; i < argc; ++i) {
        std::wstring s = argv[i];
        if (s.rfind(L"--", 0) == 0) { std::wstring v; if (i + 1 < argc && std::wstring(argv[i + 1]).rfind(L"--", 0) != 0) v = argv[++i]; a.opt[s] = v; }
        else a.pos.push_back(s);
    }
    return a;
}

static bool build_config(const Args& a, Config& c, std::wstring& err) {
    fs::path wsm = a.opt.count(L"--wsm-dir") ? fs::path(a.opt.at(L"--wsm-dir")) : (env(L"WSM_DIR").empty() ? fs::path(env(L"LOCALAPPDATA")) / L"Programs" / L"WSM" : fs::path(env(L"WSM_DIR")));
    c.root = a.opt.count(L"--root") ? fs::path(a.opt.at(L"--root")) : fs::path(env(L"USERPROFILE")) / L"WSM-Mac";
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    c.icon = fs::path(exe).parent_path() / L"wsm.ico";
    if (a.opt.count(L"--guest-root")) c.guest_root = utf16_to_utf8(a.opt.at(L"--guest-root"));
    if (c.guest_root.empty() || c.guest_root[0] != '/' || c.guest_root.find("..") != std::string::npos) { err = L"--guest-root must be an absolute path without .."; return false; }
    while (c.guest_root.size() > 1 && c.guest_root.back() == '/') c.guest_root.pop_back();
    c.ssh.key = a.opt.count(L"--key") ? fs::path(a.opt.at(L"--key")) : wsm / L"runtime" / L"config" / L"guest" / L"id_ed25519";
    std::string root8 = wsm.string();
    c.ssh.port = a.opt.count(L"--port") ? _wtoi(a.opt.at(L"--port").c_str()) : wsm::runtime::runtime_ssh_port(root8);
    c.ssh.ssh_exe = wsm::runtime::find_ssh_tool("ssh", wsm::runtime::ssh_tool_directories());
    if (c.ssh.ssh_exe.empty()) { err = L"OpenSSH client (ssh.exe) not found"; return false; }
    if (!fs::is_regular_file(c.ssh.key)) { err = L"WSM guest key not found: " + c.ssh.key.wstring() + L" (use --wsm-dir or --key)"; return false; }
    if (a.opt.count(L"--window")) c.window = std::max(1, std::min(1024, _wtoi(a.opt.at(L"--window").c_str())));
    if (a.opt.count(L"--poll")) c.poll_ms = std::max(1000, _wtoi(a.opt.at(L"--poll").c_str()));
    return true;
}
static fs::path data_dir() { return fs::path(env(L"LOCALAPPDATA")) / L"WSM-Files"; }

static int cmd_mount(const Args& a) {
    Config c; std::wstring err;
    if (!build_config(a, c, err)) { fwprintf(stderr, L"%s\n", err.c_str()); return 2; }
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\WSMFS-Mount");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { fprintf(stderr, "wsmfs is already running\n"); return 3; }
    g_stop = CreateEventW(nullptr, TRUE, FALSE, L"Local\\WSMFS-Stop"); ResetEvent(g_stop);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    std::error_code ec; fs::create_directories(data_dir(), ec);
    set_log_file(data_dir() / L"wsmfs.log", a.flag(L"--verbose"));
    Provider p(c);
    if (!p.start(err)) { fwprintf(stderr, L"mount failed: %s\n", err.c_str()); logf("mount failed"); return 4; }
    printf("mounted %s  (ssh 127.0.0.1:%d, guest %s)\nCtrl+C or `wsmfs unmount` to stop\n", c.root.string().c_str(), c.ssh.port, c.guest_root.c_str());
    while (WaitForSingleObject(g_stop, 5000) == WAIT_TIMEOUT) {
        std::ofstream(data_dir() / L"status.json", std::ios::trunc) << p.status_json();
    }
    p.stop();
    fs::remove(data_dir() / L"status.json", ec);
    CloseHandle(single);
    return 0;
}
static int cmd_unmount() {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\WSMFS-Stop");
    if (!e) { puts("not running"); return 1; }
    SetEvent(e); CloseHandle(e); puts("stop requested"); return 0;
}
void unregister_sync_root_by_root(const fs::path&);   // sync_root.cpp
static int cmd_unregister(const Args& a) {
    // Removes the "WSM Mac" navigation entry. Do this only after `unmount`; placeholders in the folder become plain
    // (possibly empty) files, so delete the folder afterwards.
    fs::path root = a.opt.count(L"--root") ? fs::path(a.opt.at(L"--root")) : fs::path(env(L"USERPROFILE")) / L"WSM-Mac";
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\WSMFS-Mount");
    if (m) { CloseHandle(m); fputs("wsmfs is running; unmount first\n", stderr); return 1; }
    unregister_sync_root_by_root(root); puts("unregistered"); return 0;
}
static int cmd_status() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\WSMFS-Mount");
    if (!m) { puts("not running"); return 1; }
    CloseHandle(m);
    std::ifstream f(data_dir() / L"status.json"); std::string s((std::istreambuf_iterator<char>(f)), {});
    printf("running %s\n", s.c_str()); return 0;
}

static int cmd_diag(const std::wstring& what, const Args& a) {
    Config c; std::wstring err;
    if (!build_config(a, c, err)) { fwprintf(stderr, L"%s\n", err.c_str()); return 2; }
    if (a.pos.empty()) { fprintf(stderr, "need a guest path\n"); return 2; }
    std::string path = utf16_to_utf8(a.pos[0]);
    SshOptions o = c.ssh; ClientOptions co; co.window = c.window; Session s([o] { return spawn_ssh_sftp(o); }, co);
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int rc;
    if (what == L"ls") {
        std::vector<DirEntry> v; rc = s.run([&](Client& cl) { return cl.listdir(path, v); });
        QueryPerformanceCounter(&t1);
        if (!rc) { for (size_t i = 0; i < v.size() && i < 20; ++i) printf("%s%s\t%llu\n", v[i].name.c_str(), v[i].attrs.is_dir() ? "/" : "", (unsigned long long)v[i].attrs.size);
                   printf("%zu entries in %.1f ms\n", v.size(), double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart)); }
    } else if (what == L"stat") {
        Attrs at; rc = s.run([&](Client& cl) { return cl.lstat(path, at); });
        if (!rc) printf("size=%llu perm=%o mtime=%u\n", (unsigned long long)at.size, at.perm, at.mtime);
    } else {   // bench: read the whole file, discard
        uint64_t total = 0; Attrs at;
        rc = s.run([&](Client& cl) { 
            if (int r = cl.stat(path, at)) return r;
            std::string h; if (int r = cl.open(path, OPEN_READ, Attrs{}, h)) return r;
            uint64_t lim = a.opt.count(L"--bytes") ? std::min<uint64_t>(at.size, _wtoi64(a.opt.at(L"--bytes").c_str())) : at.size;
            int r = cl.read_range(h, 0, lim, [&](uint64_t, const char*, size_t n) { total += n; return true; });
            cl.close(h); return r; });
        QueryPerformanceCounter(&t1);
        double sec = double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
        if (!rc) printf("read %llu bytes in %.2f s = %.1f MB/s\n", (unsigned long long)total, sec, double(total) / 1048576.0 / sec);
    }
    if (rc) { fprintf(stderr, "error: %s (%s)\n", code_name(rc), s.last_error().c_str()); return 1; }
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { puts("usage: wsmfs mount|unmount|status|ls|stat|bench [--root DIR] [--wsm-dir DIR] [--guest-root /Users/wsm] [--port N] [--key FILE] [--verbose]"); return 2; }
    std::wstring cmd = argv[1]; Args a = parse(argc, argv);
    if (cmd == L"mount") return cmd_mount(a);
    if (cmd == L"unmount") return cmd_unmount();
    if (cmd == L"status") return cmd_status();
    if (cmd == L"unregister") return cmd_unregister(a);
    if (cmd == L"ls" || cmd == L"stat" || cmd == L"bench") return cmd_diag(cmd, a);
    fprintf(stderr, "unknown command\n"); return 2;
}
