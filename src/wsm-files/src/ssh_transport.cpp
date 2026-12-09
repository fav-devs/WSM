#include "wsmfs/ssh_transport.hpp"
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace wsmfs {

static std::wstring quote(const std::wstring& s) {
    std::wstring r = L"\"";
    for (wchar_t c : s) { if (c == L'"') r += L'\\'; r += c; }
    return r + L"\"";
}
static std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

std::wstring build_ssh_command_line(const SshOptions& o) {
    std::wstring c = quote(o.ssh_exe.wstring());
    c += L" -F NUL -i " + quote(o.key.wstring()) + L" -p " + std::to_wstring(o.port);
    c += L" -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR";
    c += L" -o ConnectTimeout=" + std::to_wstring(o.connect_timeout_s);
    c += L" -o ServerAliveInterval=10 -o ServerAliveCountMax=3 -o Compression=no -o ClearAllForwardings=yes -o RequestTTY=no";
    c += L" -s " + widen(o.user) + L"@" + widen(o.host) + L" sftp";
    return c;
}

namespace {
class SshTransport : public Transport {
public:
    ~SshTransport() override {
        shutdown();
        if (err_thread_.joinable()) err_thread_.join();
        for (HANDLE h : {in_w_, out_r_, err_r_, proc_, job_}) if (h) CloseHandle(h);
    }
    bool start(const SshOptions& o, std::wstring cmd) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE in_r = nullptr, out_w = nullptr, err_w = nullptr;
        if (!CreatePipe(&in_r, &in_w_, &sa, 1 << 20) || !CreatePipe(&out_r_, &out_w, &sa, 1 << 20) ||
            !CreatePipe(&err_r_, &err_w, &sa, 64 * 1024)) return false;
        SetHandleInformation(in_w_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_r_, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.StartupInfo.wShowWindow = SW_HIDE;
        si.StartupInfo.hStdInput = in_r; si.StartupInfo.hStdOutput = out_w; si.StartupInfo.hStdError = err_w;
        HANDLE inherit[3] = {in_r, out_w, err_w};
        SIZE_T sz = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &sz);
        std::vector<char> buf(sz);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &sz);
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li);
        }
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(o.ssh_exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, nullptr,
                                 &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(si.lpAttributeList);
        CloseHandle(in_r); CloseHandle(out_w); CloseHandle(err_w);
        if (!ok) return false;
        if (job_) AssignProcessToJobObject(job_, pi.hProcess);
        ResumeThread(pi.hThread); CloseHandle(pi.hThread);
        proc_ = pi.hProcess;
        err_thread_ = std::thread([this] {
            char b[512]; DWORD n;
            while (ReadFile(err_r_, b, sizeof b, &n, nullptr) && n) {
                std::lock_guard<std::mutex> lk(emu_);
                diag_.append(b, n);
                if (diag_.size() > 2048) diag_.erase(0, diag_.size() - 2048);
            }
        });
        return true;
    }
    bool write(const void* data, size_t n) override {
        const char* p = static_cast<const char*>(data);
        if (getenv("WSMFS_TRACE")) { fprintf(stderr, "trace: write %zu bytes:", n); for (size_t i = 0; i < n && i < 40; ++i) fprintf(stderr, " %02x", (unsigned char)p[i]); fprintf(stderr, "\n"); }
        while (n) {
            DWORD w = 0;
            if (!WriteFile(in_w_, p, DWORD(std::min<size_t>(n, 1 << 20)), &w, nullptr) || !w) return false;
            p += w; n -= w;
        }
        return true;
    }
    size_t read(void* data, size_t max) override {
        DWORD r = 0;
        if (!ReadFile(out_r_, data, DWORD(std::min<size_t>(max, 1 << 20)), &r, nullptr)) { if (getenv("WSMFS_TRACE")) fprintf(stderr, "trace: read failed %lu\n", GetLastError()); return 0; }
        if (getenv("WSMFS_TRACE")) { fprintf(stderr, "trace: read %lu bytes:", r); for (DWORD i = 0; i < r && i < 40; ++i) fprintf(stderr, " %02x", ((unsigned char*)data)[i]); fprintf(stderr, "\n"); }
        return r;
    }
    void shutdown() override {
        if (!down_.exchange(true) && proc_) TerminateProcess(proc_, 1);
    }
    std::string diagnostics() override { std::lock_guard<std::mutex> lk(emu_); return diag_; }
private:
    HANDLE in_w_ = nullptr, out_r_ = nullptr, err_r_ = nullptr, proc_ = nullptr, job_ = nullptr;
    std::thread err_thread_;
    std::mutex emu_;
    std::string diag_;
    std::atomic<bool> down_{false};
};
}  // namespace

std::unique_ptr<Transport> spawn_ssh_sftp(const SshOptions& o) {
    if (o.host != "127.0.0.1" || o.port <= 0 || o.port > 65535 || o.user.empty() || o.user.find_first_of(" \"@") != std::string::npos) return nullptr;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(o.ssh_exe, ec) || !std::filesystem::is_regular_file(o.key, ec)) return nullptr;
    auto t = std::make_unique<SshTransport>();
    if (!t->start(o, build_ssh_command_line(o))) return nullptr;
    return t;
}

int ssh_exec(const SshOptions& o, const std::string& command, std::string& out, int timeout_ms) {
    out.clear();
    if (o.host != "127.0.0.1" || command.find('\\') != std::string::npos) return FAILURE;
    std::wstring cl = build_ssh_command_line(o);
    size_t at = cl.rfind(L" -s ");
    cl = cl.substr(0, at) + L" " + widen(o.user) + L"@" + widen(o.host) + L" " + quote(widen(command));
    auto t = std::make_unique<SshTransport>();
    if (!t->start(o, cl)) return NO_CONNECTION;
    std::atomic<bool> done{false}, fired{false};
    SshTransport* tp = t.get();
    std::thread watchdog([&] { for (int i = 0; i < timeout_ms / 20 && !done; ++i) Sleep(20); if (!done) { fired = true; tp->shutdown(); } });
    char buf[16384]; size_t n;
    while ((n = t->read(buf, sizeof buf)) > 0) { out.append(buf, n); if (out.size() > (4u << 20)) break; }
    done = true; watchdog.join();
    if (fired) { out.clear(); return TIMEOUT; }
    if (out.empty() && !t->diagnostics().empty()) return NO_CONNECTION;
    return OK;
}

}  // namespace wsmfs
