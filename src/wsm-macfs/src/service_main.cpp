// wsm-macfs.exe: shows the Mac's files as a Windows drive (docs/mac-in-windows.md, "Contracts between the parts").
//   wsm-macfs run --config <macfs.conf> --status <macfs-status.json> [--name Local\WSM-MacFS]
//   wsm-macfs stop
//   wsm-macfs loopback <windows folder> --mount <X: or new folder>
//   wsm-macfs check [--name Local\WSM-MacFS]
// Runs un-elevated, as the signed-in user (a drive mounted by an elevated process is invisible to Explorer).
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#ifndef PNTSTATUS_DEFINED_WSM
#define PNTSTATUS_DEFINED_WSM
typedef NTSTATUS *PNTSTATUS;   /* winfsp.h 2.x uses it; the SDK headers do not always declare it */
#endif
#include <winfsp/winfsp.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "win_host.hpp"
#include "winfsp_fs.hpp"
#include "wsm/fuse_server.hpp"
#include "wsm/macfs/fuse_client.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/name_codec.hpp"
#include "wsm/macfs/rev_client.hpp"
#include "wsm/macfs/service_config.hpp"
#include "wsm_fs_proto.h"
#include "wsm_rev_ring.h"

using namespace wsm::macfs;

namespace {

enum Exit { kOk = 0, kUsage = 2, kNoWinFsp = 3, kRunning = 4, kMountFailed = 5, kBadConfig = 6 };

const wchar_t* kServiceMutex = L"Local\\WSM-MacFS.Service";
const wchar_t* kStopEvent = L"Local\\WSM-MacFS.Stop";

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

void log(const char* fmt, const std::string& a = {}) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(stderr, "%02u:%02u:%02u wsm-macfs: ", t.wHour, t.wMinute, t.wSecond);
    std::fprintf(stderr, fmt, a.c_str());
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

bool winfsp_installed(std::wstring* dir = nullptr) {
    wchar_t buf[MAX_PATH];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\WinFsp", L"InstallDir", RRF_RT_REG_SZ, nullptr, buf,
                     &size) != ERROR_SUCCESS)
        return false;
    std::wstring d(buf);
    if (!d.empty() && d.back() != L'\\') d += L'\\';
    if (GetFileAttributesW((d + L"bin\\winfsp-x64.dll").c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    if (dir) *dir = d;
    return true;
}

// winfsp-x64.dll is delay-loaded: load it from WinFsp's install folder before the first WinFsp call.
bool load_winfsp() { return winfsp_installed() && NT_SUCCESS(FspLoad(nullptr)); }

std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
            else o += static_cast<char>(c);
        }
    }
    return o + "\"";
}

bool write_atomic(const std::wstring& path, const std::string& text) {
    if (path.empty()) return false;
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream f(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool read_file(const std::wstring& path, std::string& out, FILETIME* mtime) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return false;
    if (mtime) *mtime = d.ftLastWriteTime;
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// FuseClient needs a Transport from the start (the drive is mounted before the VM runs); this one answers ENOTCONN
// until the shared region appears, then forwards to the reverse channel.
class LateTransport : public Transport {
public:
    void attach(RevClient* rc) {
        std::lock_guard<std::mutex> g(mu_);
        rc_ = rc;
        if (rc) rt_ = std::make_unique<RevTransport>(*rc);
    }
    int call(const std::function<size_t(uint8_t*, size_t)>& build, size_t rsp_cap,
             const std::function<int(const uint8_t*, size_t)>& parse, uint32_t timeout_ms) override {
        RevTransport* t;
        {
            std::lock_guard<std::mutex> g(mu_);
            t = rt_.get();
        }
        return t ? t->call(build, rsp_cap, parse, timeout_ms) : -lx::NOTCONN;
    }
    uint64_t session() const override {
        std::lock_guard<std::mutex> g(mu_);
        return rt_ ? rt_->session() : 0;
    }
private:
    mutable std::mutex mu_;
    RevClient* rc_ = nullptr;
    std::unique_ptr<RevTransport> rt_;
};

struct Args {
    std::string cmd;
    std::wstring config, status, name = L"Local\\WSM-MacFS", folder, mount;
};

int usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  wsm-macfs run --config <macfs.conf> --status <status.json> [--name Local\\WSM-MacFS]\n"
                 "  wsm-macfs stop\n"
                 "  wsm-macfs loopback <windows folder> --mount <X: or a folder that does not exist yet>\n"
                 "  wsm-macfs check [--name Local\\WSM-MacFS]\n");
    return kUsage;
}

bool parse_args(int argc, wchar_t** argv, Args& a) {
    if (argc < 2) return false;
    a.cmd = narrow(argv[1]);
    for (int i = 2; i < argc; ++i) {
        const std::wstring k = argv[i];
        auto next = [&](std::wstring& v) { if (i + 1 >= argc) return false; v = argv[++i]; return true; };
        if (k == L"--config") { if (!next(a.config)) return false; }
        else if (k == L"--status") { if (!next(a.status)) return false; }
        else if (k == L"--name") { if (!next(a.name)) return false; }
        else if (k == L"--mount") { if (!next(a.mount)) return false; }
        else if (a.cmd == "loopback" && a.folder.empty() && k.rfind(L"--", 0) != 0) a.folder = k;
        else return false;
    }
    if (a.cmd == "run") return !a.config.empty() && !a.status.empty();
    if (a.cmd == "loopback") return !a.folder.empty() && !a.mount.empty();
    return a.cmd == "stop" || a.cmd == "check";
}

std::atomic<bool> g_stop{false};
HANDLE g_stop_event = nullptr;

BOOL WINAPI on_console(DWORD) {
    g_stop = true;
    if (g_stop_event) SetEvent(g_stop_event);
    return TRUE;
}

// ---- run ----------------------------------------------------------------------------------------------------------

class Service {
public:
    explicit Service(Args a) : a_(std::move(a)) {}

    int run() {
        load_config(true);
        if (!winfsp_ok_) {
            state_ = "winfsp_missing";
            error_ = "WinFsp is not installed";
            write_status();
            return kNoWinFsp;
        }
        if (!remount()) {
            write_status();
            return kMountFailed;
        }
        uint64_t last_try = 0;
        while (!g_stop) {
            const uint64_t now = GetTickCount64();
            if (!region_.is_open() && now - last_try >= 1000) {
                last_try = now;
                attach_region();
            }
            reload_if_changed();
            if (!vol_ && state_ == "mount_failed" && now - last_mount_try_ >= 10000) remount();   // the letter may be free now
            write_status();
            if (WaitForSingleObject(g_stop_event, 1000) == WAIT_OBJECT_0) g_stop = true;
        }
        state_ = "stopping";
        write_status();
        shutdown();
        return kOk;
    }

private:
    void load_config(bool first) {
        std::string text;
        std::vector<std::string> errs;
        ServiceConfig c;
        if (read_file(a_.config, text, &cfg_mtime_)) c = parse_service_config(text, errs);
        else cfg_mtime_ = FILETIME{};
        for (auto& e : errs) log("macfs.conf %s", e);
        config_errors_ = errs;
        cfg_ = c;
        if (first) winfsp_ok_ = load_winfsp();
    }

    void reload_if_changed() {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        FILETIME m{};
        if (GetFileAttributesExW(a_.config.c_str(), GetFileExInfoStandard, &d)) m = d.ftLastWriteTime;
        if (CompareFileTime(&m, &cfg_mtime_) == 0) return;
        const ServiceConfig old = cfg_;
        load_config(false);
        log("macfs.conf changed%s", cfg_ == old ? " (no effective change)" : "");
        if (rev_) rev_->set_config(guest_config_text(cfg_));
        set_roots();
        if (cfg_.mount != old.mount || cfg_.read_only != old.read_only || cfg_.hide_mac_files != old.hide_mac_files) remount();
    }

    void set_roots() {
        if (!vol_) return;
        std::vector<ExportRoot> roots;
        if (cfg_.disk) roots.push_back({"Macintosh HD", "/"});
        for (auto& f : cfg_.folders) roots.push_back({f.name, f.mac_path});
        vol_->set_export_roots(std::move(roots));
    }

    // The reverse channel's pump thread reaches the volume through the sinks; vol_mu_ keeps it from seeing one that is
    // being replaced.
    void drop_volume() {
        std::unique_ptr<MacVolume> old;
        {
            std::lock_guard<std::mutex> g(vol_mu_);
            old = std::move(vol_);
        }
        if (old) old->stop();
    }

    bool remount() {
        last_mount_try_ = GetTickCount64();
        drop_volume();
        client_.reset();
        ClientOptions co;
        co.hide_mac_metadata = cfg_.hide_mac_files;
        client_ = std::make_unique<FuseClient>(transport_, co);
        VolumeOptions vo;
        vo.mount = widen(cfg_.mount);
        vo.read_only = cfg_.read_only;
        vo.change_feed = true;
        auto vol = std::make_unique<MacVolume>(*client_, vo);
        std::string err;
        const uint32_t st = vol->start(err);
        if (!st) {
            std::lock_guard<std::mutex> g(vol_mu_);
            vol_ = std::move(vol);
        }
        set_roots();
        if (st) {
            char b[32];
            std::snprintf(b, sizeof b, " (0x%08lx)", static_cast<unsigned long>(st));
            state_ = "mount_failed";
            error_ = err + b;
            log("mount failed: %s", error_);
            return false;
        }
        error_.clear();
        state_.clear();
        log("mounted on %s", cfg_.mount);
        return true;
    }

    void attach_region() {
        std::string err;
        if (!region_.open(a_.name, err)) {
            if (err != last_region_err_) log("%s", err);
            last_region_err_ = err;
            return;
        }
        log("shared region open (QEMU pid %s)", std::to_string(region_.qemu_pid()));
        host_ = std::make_unique<WinRevHost>(region_);
        rev_ = std::make_unique<RevClient>(region_.base(), region_.size(), *host_);
        if (std::string g = rev_->geometry_error(); !g.empty()) {
            log("unusable shared region: %s", g);
            error_ = g;
            rev_.reset();
            return;
        }
        rev_->set_event_sink([this](const wsmfs_rev_event* ev, bool overflow) {
            std::lock_guard<std::mutex> g(vol_mu_);
            MacVolume* v = vol_.get();
            if (!v) return;
            if (overflow || !ev) { v->on_change("", 3); return; }
            const uint32_t len = ev->path_len < WSMFS_REV_EV_PATH_MAX ? ev->path_len : WSMFS_REV_EV_PATH_MAX;
            v->on_change(std::string(reinterpret_cast<const char*>(ev->path), len), ev->kind);
        });
        rev_->set_session_sink([this](uint64_t) {
            std::lock_guard<std::mutex> g(vol_mu_);
            if (MacVolume* v = vol_.get()) v->on_change("", 3);
        });
        rev_->set_config(guest_config_text(cfg_));
        rev_->start();
        transport_.attach(rev_.get());
    }

    void shutdown() {
        drop_volume();
        transport_.attach(nullptr);
        if (rev_) { rev_->stop(); rev_.reset(); }
        client_.reset();
    }

    void write_status() {
        std::string state = state_;
        uint32_t gs = 0;
        std::string gmsg, ginfo;
        RevStats rs{};
        if (state.empty()) {
            if (!rev_) state = "offline";
            else {
                switch (rev_->state()) {
                case LinkState::Live: state = "live"; break;
                case LinkState::NoGuest: state = "no_guest"; break;
                case LinkState::Resetting: state = "resetting"; break;
                default: state = "offline"; break;
                }
            }
        }
        if (rev_) {
            gs = rev_->guest_status();
            gmsg = rev_->guest_msg();
            ginfo = rev_->guest_info();
            rs = rev_->stats();
        }
        ClientStats cs = client_ ? client_->stats() : ClientStats{};
        VolumeStats vs = vol_ ? vol_->stats() : VolumeStats{};
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        const uint64_t unix_ms =
            ((static_cast<uint64_t>(ft.dwHighDateTime) << 32 | ft.dwLowDateTime) - 116444736000000000ULL) / 10000;
        std::string error = error_;
        if (error.empty() && !config_errors_.empty()) error = "macfs.conf " + config_errors_.front();
        std::string j = "{\"version\":1,\"pid\":" + std::to_string(GetCurrentProcessId()) +
                        ",\"updated_ms\":" + std::to_string(unix_ms) + ",\"state\":" + json_str(state) +
                        ",\"mount\":" + json_str(cfg_.mount) + ",\"mounted\":" + (vol_ && vol_->mounted() ? "true" : "false") +
                        ",\"read_only\":" + (cfg_.read_only ? "true" : "false") + ",\"exports\":[";
        auto names = export_names(cfg_);
        for (size_t i = 0; i < names.size(); ++i) j += (i ? "," : "") + json_str(names[i]);
        j += "],\"guest\":{\"status\":" + std::to_string(gs) +
             ",\"serving\":" + ((gs & WSMFS_REV_GS_SERVING) ? "true" : "false") +
             ",\"need_fda\":" + ((gs & WSMFS_REV_GS_NEED_FDA) ? "true" : "false") +
             ",\"no_user\":" + ((gs & WSMFS_REV_GS_NO_USER) ? "true" : "false") +
             ",\"config_bad\":" + ((gs & WSMFS_REV_GS_CONFIG_BAD) ? "true" : "false") +
             ",\"message\":" + json_str(gmsg) + ",\"info\":" + json_str(ginfo) + "}" +
             ",\"stats\":{\"requests\":" + std::to_string(cs.requests) +
             ",\"bytes_read\":" + std::to_string(vs.bytes_read) +
             ",\"bytes_written\":" + std::to_string(vs.bytes_written) +
             ",\"cache_hits\":" + std::to_string(cs.attr_hits + cs.list_hits) +
             ",\"sessions\":" + std::to_string(rs.sessions) + "}" +
             ",\"error\":" + json_str(error) + "}\n";
        if (j != last_status_body_ || GetTickCount64() - last_status_ms_ >= 1000) {
            write_atomic(a_.status, j);
            last_status_body_ = j;
            last_status_ms_ = GetTickCount64();
        }
    }

    Args a_;
    ServiceConfig cfg_;
    std::vector<std::string> config_errors_;
    FILETIME cfg_mtime_{};
    bool winfsp_ok_ = false;
    std::string state_, error_, last_region_err_, last_status_body_;
    uint64_t last_status_ms_ = 0, last_mount_try_ = 0;
    std::mutex vol_mu_;

    SharedRegion region_;
    std::unique_ptr<WinRevHost> host_;
    std::unique_ptr<RevClient> rev_;
    LateTransport transport_;
    std::unique_ptr<FuseClient> client_;
    std::unique_ptr<MacVolume> vol_;
};

int cmd_run(const Args& a) {
    HANDLE mtx = CreateMutexW(nullptr, TRUE, kServiceMutex);
    if (!mtx) return kRunning;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // The owner may have died: an abandoned mutex can be taken over.
        const DWORD w = WaitForSingleObject(mtx, 0);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            std::fprintf(stderr, "wsm-macfs is already running\n");
            CloseHandle(mtx);
            return kRunning;
        }
    }
    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, kStopEvent);
    if (g_stop_event) ResetEvent(g_stop_event);
    SetConsoleCtrlHandler(on_console, TRUE);
    int rc;
    {
        Service s(a);
        rc = s.run();
    }
    ReleaseMutex(mtx);
    CloseHandle(mtx);
    return rc;
}

int cmd_stop() {
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEvent);
    HANDLE mtx = OpenMutexW(SYNCHRONIZE, FALSE, kServiceMutex);
    if (!mtx) {
        if (ev) CloseHandle(ev);
        std::printf("not running\n");
        return kOk;
    }
    if (ev) { SetEvent(ev); CloseHandle(ev); }
    const DWORD w = WaitForSingleObject(mtx, 10000);
    if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) ReleaseMutex(mtx);
    CloseHandle(mtx);
    if (w == WAIT_TIMEOUT) {
        std::fprintf(stderr, "wsm-macfs did not stop within 10 s\n");
        return 1;
    }
    std::printf("stopped\n");
    return kOk;
}

int cmd_check(const Args& a) {
    std::wstring dir;
    const bool fsp = winfsp_installed(&dir);
    std::printf("WinFsp        : %s\n", fsp ? ("installed (" + narrow(dir) + ")").c_str() : "NOT installed (https://winfsp.dev)");
    SharedRegion r;
    std::string err;
    if (r.open(a.name, err)) {
        std::printf("shared region : %s open, QEMU pid %u, session %s\n", narrow(a.name).c_str(), r.qemu_pid(),
                    wsmr_session_valid(r.base()) ? "valid" : "not valid (Mac daemon not attached)");
    } else {
        std::printf("shared region : %s\n", err.c_str());
    }
    HANDLE mtx = OpenMutexW(SYNCHRONIZE, FALSE, kServiceMutex);
    std::printf("service       : %s\n", mtx ? "running" : "not running");
    if (mtx) CloseHandle(mtx);
    return fsp ? kOk : kNoWinFsp;
}

// Development mode: a Windows folder through FuseServer -> FuseClient -> WinFsp, no VM.
int cmd_loopback(const Args& a) {
    if (!load_winfsp()) { std::fprintf(stderr, "WinFsp is not installed\n"); return kNoWinFsp; }
    wsm::virtiofs::ServerOptions so;
    so.root = a.folder;
    so.attr_timeout_s = 1.0;
    auto server = std::make_shared<wsm::virtiofs::FuseServer>(so);
    DirectTransport t([server](const uint8_t* req, size_t len, uint8_t* rsp, size_t cap) -> size_t {
        std::vector<uint8_t> r = server->handle(req, len);
        if (r.size() > cap) return 0;
        if (!r.empty()) std::memcpy(rsp, r.data(), r.size());
        return r.size();
    });
    ClientOptions co;
    co.use_server_ttl = true;
    co.hide_mac_metadata = false;
    FuseClient c(t, co);
    if (int r = c.connect()) { std::fprintf(stderr, "FUSE INIT failed (%d)\n", r); return kMountFailed; }
    VolumeOptions vo;
    vo.mount = a.mount;
    vo.change_feed = false;
    vo.root_is_exports = false;
    vo.label = L"Loopback";
    MacVolume v(c, vo);
    std::string err;
    if (uint32_t st = v.start(err)) {
        std::fprintf(stderr, "mount failed: %s (0x%08lx)\n", err.c_str(), static_cast<unsigned long>(st));
        return kMountFailed;
    }
    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(on_console, TRUE);
    std::printf("%s mounted on %s; Ctrl+C to stop\n", narrow(a.folder).c_str(), narrow(a.mount).c_str());
    WaitForSingleObject(g_stop_event, INFINITE);
    v.stop();
    return kOk;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    Args a;
    if (!parse_args(argc, argv, a)) return usage();
    if (a.cmd == "run") return cmd_run(a);
    if (a.cmd == "stop") return cmd_stop();
    if (a.cmd == "check") return cmd_check(a);
    if (a.cmd == "loopback") return cmd_loopback(a);
    return usage();
}
