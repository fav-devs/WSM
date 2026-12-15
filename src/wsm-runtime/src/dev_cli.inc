// `wsm dev` and `wsm dev bench` (docs/wsm-dev.md): the Win32 plumbing. Included by agent_cli.cpp, whose ssh, console,
// wake and keep-awake helpers it uses. Every decision is in wsm/dev_loop.hpp (tested on Linux in
// tests/wsm_dev_loop_tests.cpp); the Mac side is src/wsm-guest/dev/wsm-dev.mjs (tests/dev/wsm-dev.test.mjs), embedded
// here at build time and uploaded at the start of each session.
//
// UNTESTED ON WINDOWS: written and type-checked (MinGW, -fsyntax-only) without a Windows PC or a Mac guest.
// Included inside namespace wsm::agentcli: its headers (wsm/dev_loop.hpp, <condition_variable>, <map>, <mutex>, <optional>)
// are at the top of agent_cli.cpp.
namespace dl = wsm::runtime::devloop;

// The Mac helper's text: generated from src/wsm-guest/dev/wsm-dev.mjs by embed_text.cmake (chunks: MSVC limits one literal).
static std::string guest_helper_text() {
    static const char* const parts[] = {
#include "wsm_dev_guest_script.inc"
    };
    std::string s;
    for (const char* p : parts) s += p;
    return s;
}

static double precise_ms() {
    static const double freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / freq;
}
static int64_t now_ms() { return static_cast<int64_t>(GetTickCount64()); }

// ------------------------------------------------------------------ the console: messages above one status line

static std::atomic<bool> g_dev_quit{false};
static BOOL WINAPI dev_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) { g_dev_quit.store(true); return TRUE; }
    return FALSE;
}

class Screen {
public:
    explicit Screen(bool console) : console_(console) {}
    void say(const std::string& line) {
        std::lock_guard<std::mutex> l(mu_);
        clear();
        out(line + "\n");
        draw();
    }
    void status(const std::string& s) {
        std::lock_guard<std::mutex> l(mu_);
        if (s == last_) return;
        last_ = s;
        if (console_) { clear(); draw(); }
        else out(s + "\n");   // a pipe or a file: only changes, one per line
    }
    void done() { std::lock_guard<std::mutex> l(mu_); if (console_ && !last_.empty()) { clear(); out(last_ + "\n"); } last_.clear(); }
    size_t width() const {
        CONSOLE_SCREEN_BUFFER_INFO i;
        if (console_ && GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &i)) return static_cast<size_t>(i.srWindow.Right - i.srWindow.Left + 1);
        return 0;
    }
private:
    void clear() { if (console_ && !last_.empty()) out("\r\x1b[2K"); }
    void draw() { if (console_ && !last_.empty()) out(last_); }
    bool console_;
    std::mutex mu_;
    std::string last_;
};

// The session's log file (runtime\\logs\\dev-<project>.log), written from several threads.
class DevLog {
public:
    void open(const fs::path& p) { std::lock_guard<std::mutex> l(mu_); f_.open(p, std::ios::app); }
    void line(const std::string& s) { std::lock_guard<std::mutex> l(mu_); if (f_) f_ << s << "\n" << std::flush; }
private:
    std::mutex mu_;
    std::ofstream f_;
};

// ------------------------------------------------------------------ child processes with pipes

// A child (ssh, or node.exe for Metro) in a job of its own, so stopping it also stops what it started (Metro's workers).
// stdout and stderr arrive as lines on a reader thread.
class Child {
public:
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() { stop(0); }

    bool start(const std::wstring& cmdline, const std::wstring& cwd, const std::wstring& env_block,
               std::function<void(const std::string&)> on_line, std::string& error) {
        stop(0);
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 1 << 16)) {
            for (HANDLE h : {in_r, in_w, out_r, out_w}) if (h) CloseHandle(h);
            error = "could not create pipes";
            return false;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<unsigned char> attr_buf(size);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        HANDLE inherit[2] = {in_r, out_w};
        const bool have_list = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                               UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in_r;
        si.StartupInfo.hStdOutput = out_w;
        si.StartupInfo.hStdError = out_w;
        if (have_list) si.lpAttributeList = attrs;
        std::wstring cmd = cmdline;
        PROCESS_INFORMATION pi{};
        const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | (have_list ? EXTENDED_STARTUPINFO_PRESENT : 0);
        const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags,
                                       env_block.empty() ? nullptr : const_cast<wchar_t*>(env_block.c_str()),
                                       cwd.empty() ? nullptr : cwd.c_str(), reinterpret_cast<STARTUPINFOW*>(&si), &pi);
        const DWORD start_error = GetLastError();
        if (have_list) DeleteProcThreadAttributeList(attrs);
        CloseHandle(in_r);
        CloseHandle(out_w);
        if (!ok) {
            CloseHandle(in_w); CloseHandle(out_r);
            error = "could not start it (error " + std::to_string(start_error) + ")";
            return false;
        }
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof info);
            AssignProcessToJobObject(job_, pi.hProcess);
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        proc_ = pi.hProcess;
        in_w_ = in_w;
        reader_ = std::thread([out_r, cb = std::move(on_line)] {
            std::string buf;
            char chunk[16384];
            DWORD n = 0;
            while (ReadFile(out_r, chunk, sizeof chunk, &n, nullptr) && n > 0) {
                buf.append(chunk, n);
                size_t nl;
                while ((nl = buf.find('\n')) != std::string::npos) {
                    std::string line = buf.substr(0, nl);
                    buf.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (cb) cb(line);
                }
            }
            if (!buf.empty() && cb) cb(buf);
            CloseHandle(out_r);
        });
        return true;
    }
    bool write(const std::string& data) {
        std::lock_guard<std::mutex> l(wmu_);
        if (!in_w_) return false;
        size_t off = 0;
        while (off < data.size()) {
            DWORD n = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, 1 << 20));
            if (!WriteFile(in_w_, data.data() + off, chunk, &n, nullptr) || n == 0) return false;
            off += n;
        }
        return true;
    }
    void close_stdin() {
        std::lock_guard<std::mutex> l(wmu_);
        if (in_w_) { CloseHandle(in_w_); in_w_ = nullptr; }
    }
    bool alive() const { return proc_ && WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT; }
    bool started() const { return proc_ != nullptr; }
    // Closes stdin (ssh passes the EOF on, and the Mac helper stops what it runs), waits up to grace_ms, then ends the job.
    void stop(DWORD grace_ms) {
        close_stdin();
        if (proc_ && grace_ms) WaitForSingleObject(proc_, grace_ms);
        if (job_) { TerminateJobObject(job_, 1); CloseHandle(job_); job_ = nullptr; }
        else if (proc_) TerminateProcess(proc_, 1);
        if (proc_) { WaitForSingleObject(proc_, 5000); CloseHandle(proc_); proc_ = nullptr; }
        if (reader_.joinable()) reader_.join();
    }
private:
    HANDLE proc_ = nullptr, in_w_ = nullptr, job_ = nullptr;
    std::thread reader_;
    std::mutex wmu_;
};

static bool start_ssh(Child& child, const Ctx& c, const std::string& remote, std::function<void(const std::string&)> on_line, std::string& err) {
    if (c.ssh.empty()) { err = "the OpenSSH client is missing (Settings > System > Optional features > OpenSSH Client)"; return false; }
    return child.start(ssh_command_line(c, ms::ssh_args(c.target, false, true, remote)), L"", L"", std::move(on_line), err);
}

// ------------------------------------------------------------------ loopback HTTP and ports (Metro on Windows)

static void wsa_once() { static const bool done = [] { WSADATA w{}; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }(); (void)done; }

static bool local_http_get(int port, const std::string& path, std::string& body, int timeout_ms) {
    wsa_once();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { closesocket(s); return false; }
    const std::string req = "GET " + path + " HTTP/1.0\r\nHost: localhost:" + std::to_string(port) + "\r\nConnection: close\r\n\r\n";
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp;
    char buf[4096];
    int n;
    while ((n = recv(s, buf, sizeof buf, 0)) > 0 && resp.size() < (1 << 20)) resp.append(buf, static_cast<size_t>(n));
    closesocket(s);
    const size_t hdr = resp.find("\r\n\r\n");
    if (resp.rfind("HTTP/1.", 0) != 0 || hdr == std::string::npos) return false;
    body = resp.substr(hdr + 4);
    return resp.compare(9, 3, "200") == 0;
}

// The first port from `from` that 127.0.0.1 can listen on (WSM's own loopback tunnels to the Mac take ports too).
static int free_local_port(int from) {
    wsa_once();
    for (int p = from; p < from + 30 && p < 65535; ++p) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return 0;
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(p));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        closesocket(s);
        if (ok) return p;
    }
    return 0;
}

// ------------------------------------------------------------------ Windows files

static std::string rel_of(const fs::path& root, const fs::path& p) {
    std::error_code ec;
    const fs::path r = p.lexically_relative(root);
    std::string s = narrow(r.wstring());
    std::replace(s.begin(), s.end(), '\\', '/');
    (void)ec;
    return s;
}
static int64_t filetime_ms(const FILETIME& ft) {
    const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return t < 116444736000000000ull ? 0 : static_cast<int64_t>((t - 116444736000000000ull) / 10000ull);
}
enum class Kind { Missing, File, Dir, Link };
static Kind file_kind(const fs::path& p, uint64_t* size = nullptr, int64_t* mtime = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return Kind::Missing;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return Kind::Link;   // symlinks and junctions are not synced
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return Kind::Dir;
    if (size) *size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    if (mtime) *mtime = filetime_ms(d.ftLastWriteTime);
    return Kind::File;
}
// An editor may still hold the file: share everything, and retry a sharing violation for a moment.
static bool read_shared(const fs::path& p, std::string& data) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) { Sleep(20); continue; }
            return false;
        }
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        data.assign(static_cast<size_t>(sz.QuadPart), '\0');
        size_t off = 0;
        DWORD n = 0;
        while (off < data.size() && ReadFile(h, data.data() + off, static_cast<DWORD>(std::min<size_t>(data.size() - off, 1 << 24)), &n, nullptr) && n > 0) off += n;
        data.resize(off);
        CloseHandle(h);
        return true;
    }
    return false;
}
static bool read_text(const fs::path& p, std::string& s) { return read_shared(p, s); }
static bool write_all(const fs::path& p, const std::string& data) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const BOOL ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) && n == data.size();
    CloseHandle(h);
    return ok != FALSE;
}

// Every file the rules keep, under root (or under root/sub).
static std::vector<dl::Entry> walk_windows(const fs::path& root, const std::vector<dl::Rule>& rules, const std::string& sub = {}) {
    std::vector<dl::Entry> out;
    std::error_code ec;
    const fs::path start = sub.empty() ? root : root / fs::path(widen(sub));
    fs::recursive_directory_iterator it(start, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        const std::string rel = rel_of(root, p);
        uint64_t size = 0;
        int64_t mtime = 0;
        const Kind k = file_kind(p, &size, &mtime);
        if (k == Kind::Link || dl::ignored(rules, rel) || !dl::safe_rel(rel)) { if (k == Kind::Dir || k == Kind::Link) it.disable_recursion_pending(); continue; }
        if (k == Kind::File) out.push_back({rel, size, mtime});
    }
    std::sort(out.begin(), out.end(), [](const dl::Entry& a, const dl::Entry& b) { return a.rel < b.rel; });
    return out;
}

// ReadDirectoryChangesW over the project, from a thread; the loop takes a batch once nothing changed for `debounce` ms.
class Watcher {
public:
    ~Watcher() { stop(); }
    bool start(const fs::path& root, std::string& err) {
        dir_ = CreateFileW(root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dir_ == INVALID_HANDLE_VALUE) { err = "cannot watch " + narrow(root.wstring()) + " (error " + std::to_string(GetLastError()) + ")"; return false; }
        stop_ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        t_ = std::thread([this] { run(); });
        return true;
    }
    void stop() {
        if (stop_ev_) SetEvent(stop_ev_);
        if (t_.joinable()) t_.join();
        if (dir_ != INVALID_HANDLE_VALUE) { CloseHandle(dir_); dir_ = INVALID_HANDLE_VALUE; }
        if (stop_ev_) { CloseHandle(stop_ev_); stop_ev_ = nullptr; }
    }
    // rel -> created (a new folder is sent whole; a folder's own "modified" is only its children changing).
    bool take(int debounce_ms, std::map<std::string, bool>& batch, bool& overflow) {
        std::lock_guard<std::mutex> l(mu_);
        if ((changed_.empty() && !overflow_) || now_ms() - last_ < debounce_ms) return false;
        batch.swap(changed_);
        changed_.clear();
        overflow = overflow_;
        overflow_ = false;
        return true;
    }
private:
    void run() {
        std::vector<DWORD> buf(16384);   // 64 KB, DWORD-aligned
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        for (;;) {
            ResetEvent(ov.hEvent);
            DWORD got = 0;
            const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
            if (!ReadDirectoryChangesW(dir_, buf.data(), static_cast<DWORD>(buf.size() * sizeof(DWORD)), TRUE, filter, nullptr, &ov, nullptr)) break;
            HANDLE w[2] = {ov.hEvent, stop_ev_};
            const DWORD r = WaitForMultipleObjects(2, w, FALSE, INFINITE);
            if (r != WAIT_OBJECT_0) { CancelIoEx(dir_, &ov); GetOverlappedResult(dir_, &ov, &got, TRUE); break; }
            if (!GetOverlappedResult(dir_, &ov, &got, FALSE)) break;
            std::lock_guard<std::mutex> l(mu_);
            last_ = now_ms();
            if (got == 0) { overflow_ = true; continue; }   // too many changes at once: the loop lists the tree again
            const auto* base = reinterpret_cast<const unsigned char*>(buf.data());
            for (size_t off = 0;;) {
                const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + off);
                std::string rel = narrow(std::wstring(fni->FileName, fni->FileNameLength / sizeof(WCHAR)));
                std::replace(rel.begin(), rel.end(), '\\', '/');
                const bool created = fni->Action == FILE_ACTION_ADDED || fni->Action == FILE_ACTION_RENAMED_NEW_NAME;
                bool& slot = changed_[rel];
                slot = slot || created;
                if (!fni->NextEntryOffset) break;
                off += fni->NextEntryOffset;
            }
        }
        CloseHandle(ov.hEvent);
    }
    HANDLE dir_ = INVALID_HANDLE_VALUE, stop_ev_ = nullptr;
    std::thread t_;
    std::mutex mu_;
    std::map<std::string, bool> changed_;
    bool overflow_ = false;
    int64_t last_ = 0;
};

// ------------------------------------------------------------------ the Mac helper's session

class Session {
public:
    bool start(const Ctx& c, const std::vector<std::string>& args, std::string& err) {
        {
            std::lock_guard<std::mutex> l(mu_);
            list_left_ = 0; list_kind_ = 0; lists_done_ = 0; need_.clear(); stale_.clear(); results_.clear(); outputs_.clear(); syncs_.clear();
        }
        return start_ssh(child_, c, dl::helper_command(args), [this](const std::string& l) { on_line(l); }, err);
    }
    bool alive() const { return child_.alive(); }
    void stop() { child_.stop(3000); cv_.notify_all(); }
    bool send(const std::string& s) { return child_.write(s); }
    bool send_file(const std::string& rel, const std::string& data, int64_t mtime) {
        return child_.write(dl::write_header(data.size(), mtime, rel) + data);
    }
    // Sends the listing; answers what the Mac copy needs and what only it has.
    bool exchange(const std::vector<dl::Entry>& files, std::vector<std::string>& need, std::vector<std::string>& stale, int timeout_ms) {
        { std::lock_guard<std::mutex> l(mu_); lists_done_ = 0; need_.clear(); stale_.clear(); }
        if (!send(dl::listing(files))) return false;
        std::unique_lock<std::mutex> l(mu_);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (lists_done_ < 2) {
            if (!child_.alive() || cv_.wait_until(l, until) == std::cv_status::timeout) return false;
        }
        need = need_; stale = stale_;
        return true;
    }
    // Everything sent before it is on the Mac's disk. ms: the round trip measured here.
    bool sync_point(int timeout_ms, dl::Reply* reply = nullptr) {
        int64_t seq;
        { std::lock_guard<std::mutex> l(mu_); seq = next_seq_++; }
        if (!send(dl::sync_line(seq))) return false;
        std::unique_lock<std::mutex> l(mu_);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!syncs_.count(seq)) {
            if (!child_.alive() || cv_.wait_until(l, until) == std::cv_status::timeout) return false;
        }
        if (reply) *reply = syncs_[seq];
        syncs_.erase(seq);
        return true;
    }
    // A control request. nullopt: no answer (the session died or the time ran out).
    std::optional<mj::Value> call(const std::string& verb, const std::string& json, int timeout_ms, std::function<void(const std::string&)> output = {}) {
        int64_t id;
        {
            std::lock_guard<std::mutex> l(mu_);
            id = next_id_++;
            if (output) outputs_[id] = std::move(output);
        }
        if (!send(dl::control_line(id, verb, json))) return std::nullopt;
        std::unique_lock<std::mutex> l(mu_);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!results_.count(id)) {
            if (g_dev_quit.load() || !child_.alive() || std::chrono::steady_clock::now() >= until) { outputs_.erase(id); return std::nullopt; }
            cv_.wait_for(l, std::chrono::milliseconds(500));
        }
        const std::string text = results_[id];
        results_.erase(id);
        outputs_.erase(id);
        mj::Value v;
        if (!mj::parse(text, v) || !v.is_obj()) return std::nullopt;
        return v;
    }
    std::function<void(const std::string&)> on_error;   // "E" lines
    std::function<void(const std::string&)> on_other;   // anything else (ssh's own messages)

private:
    void on_line(const std::string& line) {
        std::function<void(const std::string&)> cb;
        std::string arg;
        {
            std::lock_guard<std::mutex> l(mu_);
            const dl::Reply r = dl::parse_reply(line, list_left_ > 0);
            switch (r.kind) {
                case 'P':
                    (list_kind_ == 'N' ? need_ : stale_).push_back(r.text);
                    if (--list_left_ == 0) ++lists_done_;
                    break;
                case 'N': case 'X':
                    list_kind_ = r.kind;
                    list_left_ = r.id;
                    if (list_left_ <= 0) { list_left_ = 0; ++lists_done_; }
                    break;
                case 'S': syncs_[r.id] = r; break;
                case 'R': results_[r.id] = r.text; break;
                case 'O': if (outputs_.count(r.id)) { cb = outputs_[r.id]; arg = r.text; } break;
                case 'E': cb = on_error; arg = r.text; break;
                default: cb = on_other; arg = line; break;
            }
        }
        cv_.notify_all();
        if (cb) cb(arg);
    }
    Child child_;
    std::mutex mu_;
    std::condition_variable cv_;
    char list_kind_ = 0;
    int64_t list_left_ = 0;
    int lists_done_ = 0;
    std::vector<std::string> need_, stale_;
    std::map<int64_t, std::string> results_;
    std::map<int64_t, std::function<void(const std::string&)>> outputs_;
    std::map<int64_t, dl::Reply> syncs_;
    int64_t next_id_ = 1, next_seq_ = 1;
};

static bool upload_helper(const Ctx& c, std::string& err) {
    const auto r = run_captured(c, ms::ssh_args(c.target, false, true, dl::upload_command()), guest_helper_text(), 60, 1 << 16);
    if (r.started && !r.timed_out && r.exit_code == 0) return true;
    err = !r.err.empty() ? r.err : !r.error.empty() ? r.error : "could not copy wsm dev's helper into the Mac (exit " + std::to_string(r.exit_code) + ")";
    while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
    return false;
}

// ------------------------------------------------------------------ syncing Windows -> the Mac copy

struct Sync {
    fs::path src;
    std::vector<dl::Rule> rules;
    int64_t files = 0;
    double last_ms = -1;
};

static std::vector<dl::Rule> load_rules(const fs::path& src) {
    auto r = dl::default_rules();
    std::string text;
    if (read_text(src / L".wsmignore", text)) for (auto& x : dl::parse_wsmignore(text)) r.push_back(x);
    return r;
}

// The whole tree: a listing, then the files the Mac copy lacks. Files that only the Mac has are kept, or with --prune
// removed, except under a top-level folder Windows doesn't have at all (ios/ and android/ that prebuild made in the Mac).
static bool full_sync(Session& s, Sync& sy, bool prune, Screen& scr, std::string& err) {
    const double t0 = precise_ms();
    for (const auto& r : sy.rules) if (!s.send(dl::rule_line(r))) { err = "the Mac session closed"; return false; }
    const auto files = walk_windows(sy.src, sy.rules);
    std::vector<std::string> need, stale;
    if (!s.exchange(files, need, stale, 120000)) { err = "the Mac didn't answer the file listing"; return false; }
    std::map<std::string, const dl::Entry*> by_rel;
    for (const auto& f : files) by_rel[f.rel] = &f;
    uint64_t bytes = 0;
    for (const auto& rel : need) {
        std::string data;
        const auto it = by_rel.find(rel);
        if (it == by_rel.end() || !read_shared(sy.src / fs::path(widen(rel)), data)) continue;
        bytes += data.size();
        if (!s.send_file(rel, data, it->second->mtime_ms)) { err = "the Mac session closed during the copy"; return false; }
    }
    if (!s.sync_point(300000)) { err = "the Mac didn't confirm the copy"; return false; }
    sy.files += static_cast<int64_t>(need.size());
    char line[200];
    std::snprintf(line, sizeof line, "synced %zu of %zu files (%.1f MB) to the Mac copy in %.1f s", need.size(), files.size(),
                  static_cast<double>(bytes) / 1048576.0, (precise_ms() - t0) / 1000.0);
    scr.say(line);
    if (!stale.empty()) {
        std::vector<std::string> removable;
        for (const auto& rel : stale) {
            const std::string top = rel.substr(0, rel.find('/'));
            if (rel.find('/') == std::string::npos || file_kind(sy.src / fs::path(widen(top))) == Kind::Dir) removable.push_back(rel);
        }
        if (prune && !removable.empty()) {
            std::string json = "{\"paths\":[";
            for (size_t i = 0; i < removable.size(); ++i) json += (i ? "," : "") + mj::quote(removable[i]);
            json += "]}";
            const auto r = s.call("prune", json, 120000);
            scr.say("removed " + std::to_string(r ? static_cast<int64_t>(r->num("removed", 0)) : 0) + " files that Windows no longer has from the Mac copy");
        } else if (!removable.empty()) {
            scr.say(std::to_string(removable.size()) + " files exist only in the Mac copy (kept; --prune removes them), e.g. " + removable.front());
        }
    }
    return true;
}

// One batch from the watcher. Returns the paths that changed (for classify), empty when nothing was sent.
static std::vector<std::string> push_batch(Session& s, Sync& sy, const std::map<std::string, bool>& batch, std::string& err) {
    std::vector<std::string> changed;
    const double t0 = precise_ms();
    for (const auto& [rel, created] : batch) {
        if (!dl::safe_rel(rel) || dl::ignored(sy.rules, rel)) continue;
        const fs::path p = sy.src / fs::path(widen(rel));
        uint64_t size = 0;
        int64_t mtime = 0;
        switch (file_kind(p, &size, &mtime)) {
            case Kind::File: {
                std::string data;
                if (!read_shared(p, data)) continue;
                if (!s.send_file(rel, data, mtime)) { err = "the Mac session closed"; return {}; }
                changed.push_back(rel);
                break;
            }
            case Kind::Dir:
                if (!created) break;   // a folder's own change is its children changing: they come as their own events
                for (const auto& e : walk_windows(sy.src, sy.rules, rel)) {
                    std::string data;
                    if (!read_shared(sy.src / fs::path(widen(e.rel)), data)) continue;
                    if (!s.send_file(e.rel, data, e.mtime_ms)) { err = "the Mac session closed"; return {}; }
                    changed.push_back(e.rel);
                }
                break;
            case Kind::Missing:
                if (!s.send(dl::delete_line(rel))) { err = "the Mac session closed"; return {}; }
                changed.push_back(rel);
                break;
            case Kind::Link: break;
        }
    }
    if (changed.empty()) return {};
    if (!s.sync_point(60000)) { err = "the Mac didn't confirm the change"; return {}; }
    sy.files += static_cast<int64_t>(changed.size());
    sy.last_ms = precise_ms() - t0;
    return changed;
}

// ------------------------------------------------------------------ Metro, on either side

struct MetroRun {
    dl::Metro where = dl::Metro::Windows;
    std::atomic<int> port{0};
    Child proc;
    std::atomic<bool> ready{false}, exited{false};
    std::atomic<int64_t> bundles{0};
    std::mutex log_mu;
    std::ofstream log;
    std::string last_line;
    void log_line(const std::string& l) {
        std::lock_guard<std::mutex> g(log_mu);
        if (log) log << l << "\n" << std::flush;
        if (!l.empty()) last_line = l;
        if (dl::metro_bundled_line(l)) ++bundles;
    }
    void stop() { proc.stop(where == dl::Metro::Mac ? 4000 : 0); ready = false; }
};

static std::wstring env_block_for_metro() {
    // This process's environment, plus REACT_NATIVE_PACKAGER_HOSTNAME (10.0.2.2 in the URLs, and requests for that host
    // let in), minus CI (Metro stops watching files under CI=1).
    std::vector<std::wstring> vars;
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            std::wstring v(p);
            std::wstring upper = v.substr(0, v.find(L'='));
            for (auto& ch : upper) ch = static_cast<wchar_t>(towupper(ch));
            if (upper == L"CI" || upper == L"REACT_NATIVE_PACKAGER_HOSTNAME" || upper == L"FORCE_COLOR") continue;
            vars.push_back(v);
        }
        FreeEnvironmentStringsW(env);
    }
    vars.push_back(L"REACT_NATIVE_PACKAGER_HOSTNAME=10.0.2.2");
    vars.push_back(L"FORCE_COLOR=0");
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::wstring block;
    for (const auto& v : vars) { block += v; block.push_back(L'\0'); }
    block.push_back(L'\0');
    return block;
}

static std::wstring find_node() {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = SearchPathW(nullptr, L"node.exe", nullptr, MAX_PATH * 2, buf, nullptr);
    return n > 0 && n < MAX_PATH * 2 ? std::wstring(buf, n) : std::wstring();
}

static bool start_metro(MetroRun& m, const Ctx& c, dl::Metro where, const fs::path& src, const std::string& mac_dir, const std::string& project,
                        int port_from, const fs::path& log_path, std::string& err) {
    m.stop();
    m.where = where;
    m.ready = false;
    m.exited = false;
    {
        std::lock_guard<std::mutex> g(m.log_mu);
        if (m.log.is_open()) m.log.close();
        m.log.open(log_path, std::ios::app);
    }
    if (where == dl::Metro::Windows) {
        const std::wstring node = find_node();
        if (node.empty()) { err = "node.exe is not on PATH"; return false; }
        const bool expo = file_kind(src / L"node_modules" / L"expo" / L"bin" / L"cli") == Kind::File;
        const bool rn = file_kind(src / L"node_modules" / L"react-native" / L"cli.js") == Kind::File;
        m.port = free_local_port(port_from);
        if (!m.port) { err = "no free port from " + std::to_string(port_from); return false; }
        const auto args = dl::windows_metro_args(expo, rn, m.port);
        if (args.empty()) { err = "no Expo or React Native CLI in " + narrow(src.wstring()) + "\\node_modules (install the dependencies first)"; return false; }
        const std::wstring cmd = widen(ms::win_quote(narrow(node)) + " " + ms::win_command_line(args));
        return m.proc.start(cmd, src.wstring(), env_block_for_metro(), [&m](const std::string& l) { m.log_line(l); }, err);
    }
    std::vector<std::string> a = {"metro", "--name", project, "--port", std::to_string(port_from)};
    if (!mac_dir.empty()) { a.push_back("--dir"); a.push_back(mac_dir); }
    m.port = port_from;
    return start_ssh(m.proc, c, dl::helper_command(a), [&m](const std::string& l) {
        if (l == "READY") m.ready = true;
        else if (l.rfind("PORT ", 0) == 0) m.port = std::atoi(l.c_str() + 5);
        else if (l.rfind("EXIT", 0) == 0) { m.exited = true; m.log_line("metro: " + l); }
        else m.log_line(l.rfind("M ", 0) == 0 ? l.substr(2) : l);
    }, err);
}

// Polls Windows Metro's /status; the Mac one says READY itself.
static void refresh_metro_ready(MetroRun& m) {
    if (m.where != dl::Metro::Windows || m.ready || !m.proc.alive()) return;
    std::string body;
    if (local_http_get(m.port, "/status", body, 1500) && body.find("packager-status:running") != std::string::npos) m.ready = true;
}
static bool wait_metro(MetroRun& m, int timeout_s) {
    const int64_t end = now_ms() + timeout_s * 1000;
    while (now_ms() < end && !g_dev_quit.load()) {
        refresh_metro_ready(m);
        if (m.ready) return true;
        if (!m.proc.alive() || m.exited) return false;
        Sleep(250);
    }
    return false;
}

// ------------------------------------------------------------------ the dev client

static std::string probe_args(const dl::Options& o) {
    std::string j = "{";
    if (!o.profile.empty()) j += "\"profile\":" + mj::quote(o.profile);
    if (!o.simulator.empty()) j += std::string(j.size() > 1 ? "," : "") + "\"simulator\":" + mj::quote(o.simulator);
    return j + "}";
}
static std::string json_error_of(const std::optional<mj::Value>& v, const char* what) {
    if (!v) return std::string("the Mac didn't answer (") + what + ")";
    const std::string e = v->str("error");
    return e.empty() ? std::string(what) + " failed" : e;
}

// Keep, install or build the dev client, until one with the current native fingerprint is on the simulator (or the
// person said --no-rebuild and one is there). Long builds print their output above the status line.
static bool ensure_dev_client(Session& s, const dl::Options& o, dl::Probe& p, Screen& scr, DevLog& log, std::string& err) {
    bool after_build = false;
    bool deps_done = false;
    for (int round = 0; round < 4; ++round) {
        scr.status("checking the dev client (native fingerprint)...");
        auto v = s.call("probe", probe_args(o), 10 * 60 * 1000);
        if (!v) { err = json_error_of(v, "probe"); return false; }
        p = dl::parse_probe(mcp::dump(*v));
        if (p.ok && p.exists && p.package_json && !p.deps_current && !deps_done) {
            deps_done = true;
            scr.say("installing JavaScript dependencies in the Mac copy (" + p.dir + ")...");
            auto d = s.call("deps", "{}", 60 * 60 * 1000, [&](const std::string& l) { log.line("deps: " + l); });
            if (!d || !d->boolean("ok", false)) { err = json_error_of(d, "installing dependencies in the Mac"); return false; }
            continue;   // node_modules is part of the fingerprint: look again
        }
        dl::InstallPlan plan = dl::plan_install(p, o.build, after_build);
        if (plan.step == dl::InstallStep::Build && !o.rebuild && !after_build && p.installed_on_sim && p.installed_udid == p.sim_udid) {
            scr.say("native code changed (" + plan.why + "), keeping the installed dev client: --no-rebuild. JavaScript that needs the new native code will fail.");
            return true;
        }
        switch (plan.step) {
            case dl::InstallStep::Ready:
                if (plan.warn) scr.say("note: " + plan.why);
                return true;
            case dl::InstallStep::Fail:
                err = plan.why;
                return false;
            case dl::InstallStep::Install: {
                scr.status("installing the dev client in " + p.sim_name + "...");
                const std::string json = "{\"artifact\":" + mj::quote(plan.artifact) + ",\"udid\":" + mj::quote(p.sim_udid) +
                                         ",\"fingerprint\":" + mj::quote(p.fingerprint) + ",\"profile\":" + mj::quote(p.profile) + "}";
                auto r = s.call("install", json, 15 * 60 * 1000);
                if (!r || !r->boolean("ok", false)) { err = json_error_of(r, "installing the dev client"); return false; }
                scr.say("installed the dev client (" + (plan.why.empty() ? std::string("from ") + plan.artifact : plan.why) + ")");
                after_build = true;   // the next probe must find it Ready
                continue;
            }
            case dl::InstallStep::Build: {
                scr.say("building the dev client in the Mac with macbuild (" + plan.why + "); this is the long one, about 20-30 min...");
                const int64_t t0 = now_ms();
                auto r = s.call("build", "{\"profile\":" + mj::quote(p.profile) + "}", 3 * 60 * 60 * 1000, [&](const std::string& l) {
                    log.line("build: " + l);
                    scr.status("building the dev client (" + std::to_string((now_ms() - t0) / 60000) + " min): " + l.substr(0, 80));
                });
                if (!r || !r->boolean("ok", false)) { err = json_error_of(r, "the build"); return false; }
                scr.say("built the dev client in " + std::to_string((now_ms() - t0) / 60000) + " min");
                after_build = true;
                continue;
            }
        }
    }
    err = "the dev client did not settle after a build and an install";
    return false;
}

static bool open_app(Session& s, const dl::Probe& p, const MetroRun& m, std::string& err) {
    const std::string json = "{\"udid\":" + mj::quote(p.sim_udid) + ",\"url\":" + mj::quote(dl::metro_url(m.where, m.port)) + "}";
    auto r = s.call("open", json, 3 * 60 * 1000);
    if (!r || !r->boolean("ok", false)) { err = json_error_of(r, "opening the app"); return false; }
    return true;
}

// ------------------------------------------------------------------ shared start-up

struct DevCtx {
    dl::Options o;
    fs::path src;              // empty: the project is only in the Mac
    std::string mac_dir;       // as given; the helper resolves the default
    fs::path log_path, metro_log;
};

static bool resolve_project(DevCtx& d, std::string& err) {
    std::error_code ec;
    if (!d.o.src.empty()) {
        d.src = fs::absolute(fs::path(widen(d.o.src)), ec);
        if (file_kind(d.src / L"package.json") != Kind::File) { err = narrow(d.src.wstring()) + " has no package.json"; return false; }
    } else if (d.o.sync) {
        // The current folder, when it is a project, and (if a name was given) this project: `wsm dev other` in another
        // app's folder must not copy that app over other's Mac copy.
        const fs::path cwd = fs::current_path(ec);
        if (!ec && file_kind(cwd / L"package.json") == Kind::File) {
            const std::string folder = dl::name_from_folder(narrow(cwd.wstring()));
            if (d.o.project.empty() || _stricmp(folder.c_str(), d.o.project.c_str()) == 0) d.src = cwd;
            else {
                err = "this folder (" + narrow(cwd.wstring()) + ") is a different project than \"" + d.o.project +
                      "\". Run wsm dev in " + d.o.project + "'s folder, pass --src DIR, or --no-sync for the Mac copy alone";
                return false;
            }
        }
    }
    if (!d.o.sync) d.src.clear();
    if (d.o.project.empty()) {
        if (d.src.empty()) { err = "name the project (wsm dev NAME), or run wsm dev in its Windows folder"; return false; }
        d.o.project = dl::name_from_folder(narrow(d.src.wstring()));
        if (d.o.project.empty()) { err = "can't make a project name from this folder's name; give one: wsm dev NAME"; return false; }
    }
    d.mac_dir = d.o.mac_dir;
    return true;
}

static bool start_session(Session& s, const Ctx& c, const DevCtx& d, Screen& scr, DevLog& log, std::string& err) {
    if (!upload_helper(c, err)) return false;
    s.on_error = [&scr, &log](const std::string& e) { log.line("mac: " + e); if (e.rfind("refused", 0) != 0) scr.say("mac: " + e); };
    s.on_other = [&log](const std::string& l) { log.line("ssh: " + l); };
    if (!s.start(c, dl::session_args(d.o.project, d.mac_dir), err)) return false;
    auto v = s.call("ping", "{}", 30000);
    if (!v) { err = "the Mac helper didn't start (see the log)"; return false; }
    return true;
}

static dl::Bench load_bench(const Ctx& c) {
    std::string text;
    if (!read_text(c.root / L"runtime" / L"config" / L"dev-bench.json", text)) return {};
    return dl::parse_bench(text);
}

// ------------------------------------------------------------------ wsm dev

static int cmd_dev_run(const Ctx& c, DevCtx& d) {
    Screen scr(is_console(STD_OUTPUT_HANDLE));
    std::error_code ec;
    fs::create_directories(c.root / L"runtime" / L"logs", ec);
    d.log_path = c.root / L"runtime" / L"logs" / widen("dev-" + d.o.project + ".log");
    d.metro_log = c.root / L"runtime" / L"logs" / widen("dev-" + d.o.project + "-metro.log");
    DevLog log;
    log.open(d.log_path);
    log.line("---- wsm dev " + d.o.project + " " + std::to_string(ag::now_ms()));

    std::string why;
    const Ready rd = ensure_ready(c, StartMode::Start, 300, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm dev: " + why + "\n"); return exit_for(rd); }
    const KeepAwake awake(c);   // POST /api/vm/busy every 30 s: no idle pause while the loop runs

    // Where Metro runs.
    dl::MetroInput mi;
    mi.requested = d.o.metro;
    mi.windows_src = !d.src.empty();
    mi.windows_node = !find_node().empty();
    mi.bench = load_bench(c);
    const dl::MetroChoice choice = dl::choose_metro(mi);
    if (choice.error) { err("wsm dev: " + choice.why + "\n"); return ms::kUsage; }
    if (choice.metro == dl::Metro::Windows && file_kind(d.src / L"node_modules") != Kind::Dir) {
        err("wsm dev: " + narrow(d.src.wstring()) + " has no node_modules. Install the dependencies on Windows (npm install), or use --metro mac.\n");
        return ms::kFailed;
    }
    scr.say("wsm dev " + d.o.project + (d.src.empty() ? std::string(" (in the Mac only)") : " from " + narrow(d.src.wstring())) +
            "; Metro on " + (choice.metro == dl::Metro::Windows ? "Windows" : "the Mac") + ": " + choice.why);
    scr.say("logs: " + narrow(d.log_path.wstring()) + " and " + narrow(d.metro_log.wstring()) + "   keys: r reload, q quit");

    Session session;
    std::string e;
    if (!start_session(session, c, d, scr, log, e)) { err("wsm dev: " + e + "\n"); return ms::kFailed; }
    Sync sy;
    sy.src = d.src;
    if (!d.src.empty()) {
        sy.rules = load_rules(d.src);
        scr.status("syncing the project to the Mac copy...");
        if (!full_sync(session, sy, d.o.prune, scr, e)) { err("wsm dev: " + e + "\n"); return ms::kFailed; }
    }

    dl::Probe probe;
    if (!ensure_dev_client(session, d.o, probe, scr, log, e)) { scr.done(); err("wsm dev: " + e + "\n"); return ms::kFailed; }
    std::string installed_fp = probe.fingerprint.empty() ? probe.installed_fingerprint : probe.fingerprint;

    MetroRun metro;
    scr.status("starting Metro...");
    if (!start_metro(metro, c, choice.metro, d.src, d.mac_dir, d.o.project, d.o.port, d.metro_log, e)) { err("wsm dev: Metro: " + e + "\n"); return ms::kFailed; }
    if (!wait_metro(metro, 300)) {
        scr.done();
        err("wsm dev: Metro didn't start: " + metro.last_line + "\n  (log: " + narrow(d.metro_log.wstring()) + ")\n");
        return ms::kFailed;
    }
    if (d.o.open && !open_app(session, probe, metro, e)) scr.say("couldn't open the app: " + e);

    Watcher watcher;
    if (!d.src.empty() && !watcher.start(d.src, e)) scr.say("not watching for changes: " + e);

    SetConsoleCtrlHandler(dev_ctrl, TRUE);
    const bool keys = is_console(STD_INPUT_HANDLE);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);

    // The loop's state. Two helper threads use the session too: the worker (the slow native check: fingerprint, maybe a
    // 24-minute build) and the app check (is the app still running in the simulator, every 6 s). The main thread
    // syncs, watches health, restarts things and draws the status line; it never waits on either.
    dl::Health h;
    h.open_app = d.o.open;
    int64_t next_check = 0, native_quiet_since = 0;
    int session_attempts = 0, metro_attempts = 0;
    int64_t session_retry_at = 0, metro_retry_at = 0;
    std::atomic<bool> worker_busy{false}, app_check_busy{false};
    std::atomic<int> app_down{0};
    std::atomic<int64_t> next_app_check{now_ms() + 8000};
    std::mutex probe_mu;   // probe, installed_fp, native_state
    std::string native_state = probe.fingerprint.empty() ? "unknown" : probe.fingerprint.substr(0, 7);
    std::thread worker, app_check;
    bool deps_hint_shown = false;
    dl::StatusView view;
    view.project = d.o.project;
    auto cur_probe = [&] { std::lock_guard<std::mutex> g(probe_mu); return probe; };
    auto set_native = [&](const std::string& st) { std::lock_guard<std::mutex> g(probe_mu); native_state = st; };

    auto native_check = [&] {
        // The Mac copy's dependencies first if package.json or a lockfile changed (autolinking is in the fingerprint).
        set_native("checking");
        const dl::Probe p0 = cur_probe();
        auto dep = session.call("deps", "{}", 60 * 60 * 1000, [&](const std::string& l) { log.line("deps: " + l); });
        auto v = session.call("fingerprint", "{\"profile\":" + mj::quote(p0.profile) + "}", 10 * 60 * 1000);
        if (!v || !dep) { set_native("check failed"); return; }
        const std::string now_fp = v->str("hash");
        std::string inst;
        { std::lock_guard<std::mutex> g(probe_mu); inst = installed_fp; }
        const dl::NativeStep step = dl::on_fingerprint(inst, now_fp, d.o.rebuild);
        if (step == dl::NativeStep::Nothing) { set_native(now_fp.empty() ? "unknown" : now_fp.substr(0, 7)); return; }
        if (step == dl::NativeStep::WarnOnly) {
            set_native("changed (--no-rebuild)");
            scr.say("native code changed (fingerprint " + now_fp.substr(0, 7) + "); the dev client needs a new build: run wsm dev without --no-rebuild, or with --build");
            return;
        }
        scr.say("native code changed (fingerprint " + inst.substr(0, 7) + " -> " + now_fp.substr(0, 7) + "): rebuilding the dev client; JavaScript keeps reloading meanwhile");
        set_native("rebuilding");
        dl::Probe p2;
        std::string e2;
        if (!ensure_dev_client(session, d.o, p2, scr, log, e2)) { set_native("rebuild failed"); scr.say("rebuild failed: " + e2); return; }
        {
            std::lock_guard<std::mutex> g(probe_mu);
            probe = p2;
            installed_fp = p2.fingerprint;
            native_state = p2.fingerprint.empty() ? "unknown" : p2.fingerprint.substr(0, 7);
        }
        std::string oe;
        if (d.o.open && !open_app(session, p2, metro, oe)) scr.say("couldn't open the app: " + oe);
    };
    auto join_threads = [&] {
        if (worker.joinable() && !worker_busy.load()) worker.join();
        if (app_check.joinable() && !app_check_busy.load()) app_check.join();
    };

    bool quit = false;
    while (!quit && !g_dev_quit.load()) {
        // Keys: r reloads (opens the app at Metro's URL again), q quits.
        if (keys) {
            DWORD n = 0;
            while (GetNumberOfConsoleInputEvents(in, &n) && n > 0) {
                INPUT_RECORD rec;
                DWORD got = 0;
                if (!ReadConsoleInputW(in, &rec, 1, &got) || got == 0) break;
                if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;
                const wchar_t ch = rec.Event.KeyEvent.uChar.UnicodeChar;
                if (ch == L'q' || ch == L'Q') quit = true;
                else if ((ch == L'r' || ch == L'R') && session.alive() && metro.ready) {
                    if (!open_app(session, cur_probe(), metro, e)) { scr.say("reload failed: " + e); e.clear(); }
                }
            }
        }
        // Changes on Windows -> the Mac copy.
        std::map<std::string, bool> batch;
        bool overflow = false;
        if (!d.src.empty() && session.alive() && h.mac_ready && watcher.take(20, batch, overflow)) {
            if (overflow) {
                if (!full_sync(session, sy, false, scr, e)) { log.line("sync: " + e); e.clear(); }
                h.native_dirty = true;
                native_quiet_since = now_ms();
            } else {
                const auto changed = push_batch(session, sy, batch, e);
                if (!e.empty()) { log.line("sync: " + e); e.clear(); }
                const dl::ChangeKinds k = dl::classify(changed);
                if (k.native) { h.native_dirty = true; native_quiet_since = now_ms(); }
                if (k.metro) { h.metro_dirty = true; scr.say("Metro's config changed: restarting Metro"); }
                if (k.deps && metro.where == dl::Metro::Windows && !deps_hint_shown) {
                    deps_hint_shown = true;
                    scr.say("package.json or a lockfile changed: run the install on Windows too (Metro here uses the Windows node_modules)");
                }
            }
        }
        // Health, every 2 s.
        if (now_ms() >= next_check) {
            next_check = now_ms() + 2000;
            join_threads();
            ms::VmStatus st;
            bool up = false;
            const bool got = get_status(c, st, up);
            h.daemon_up = up;
            h.mac_ready = got && ms::ready(st);
            h.mac_state = !got ? "unknown" : st.state == "paused" ? "resting" : st.state == "stopped" ? "shut down" : h.mac_ready ? "ready" : st.state;
            if (!h.mac_ready) h.disconnected = true;
            h.session_alive = session.alive();
            h.metro_alive = metro.proc.alive() && !metro.exited;
            refresh_metro_ready(metro);
            h.metro_ready = metro.ready;
            h.building = worker_busy.load();
            h.app_down_checks = app_down.load();
            if (h.mac_ready && h.session_alive && h.metro_ready && !h.building && d.o.open && !app_check_busy.load() && now_ms() >= next_app_check.load()) {
                if (app_check.joinable()) app_check.join();
                app_check_busy = true;
                app_check = std::thread([&] {
                    auto a = session.call("alive", "{\"udid\":" + mj::quote(cur_probe().sim_udid) + "}", 20000);
                    if (a && a->boolean("ok", false)) app_down = a->boolean("running", false) ? 0 : app_down.load() + 1;
                    next_app_check = now_ms() + 6000;
                    app_check_busy = false;
                });
            }
        }
        // A native change waits for 3 s of quiet: an install rewrites package.json and the lockfile one after the other.
        dl::Health act = h;
        act.native_dirty = h.native_dirty && now_ms() - native_quiet_since > 3000;
        switch (dl::next_action(act)) {
            case dl::Action::None:
            case dl::Action::WaitWsm:
            case dl::Action::WaitMac:
                break;
            case dl::Action::Reconnect:
            case dl::Action::RestartSession: {
                if (now_ms() < session_retry_at) break;
                bool restarted = false;
                if (!session.alive()) {
                    // A dead session ends the worker's and the app check's calls at once; wait for them, then start over.
                    if (worker_busy.load() || app_check_busy.load()) break;
                    join_threads();
                    session_retry_at = now_ms() + dl::backoff_ms(++session_attempts);
                    scr.status("reconnecting to the Mac...");
                    session.stop();
                    if (!start_session(session, c, d, scr, log, e)) { log.line("reconnect: " + e); e.clear(); break; }
                    if (!d.src.empty() && !full_sync(session, sy, false, scr, e)) { log.line("reconnect sync: " + e); e.clear(); session.stop(); break; }
                    restarted = true;
                }
                const bool was_away = h.disconnected;
                h.disconnected = false;
                h.session_alive = true;
                session_attempts = 0;
                if (restarted && !d.src.empty()) { h.native_dirty = true; native_quiet_since = now_ms(); }   // changes may have been missed
                if (restarted || was_away) {
                    scr.say(restarted ? "reconnected to the Mac" : "the Mac is back");
                    app_down = 0;
                    if (metro.proc.alive() && metro.ready && d.o.open && !open_app(session, cur_probe(), metro, e)) { scr.say("couldn't reopen the app: " + e); e.clear(); }
                }
                break;
            }
            case dl::Action::RestartMetro: {
                if (now_ms() < metro_retry_at) break;
                metro_retry_at = now_ms() + dl::backoff_ms(++metro_attempts);
                if (!h.metro_dirty) scr.say("Metro stopped (" + metro.last_line + "); starting it again");
                h.metro_dirty = false;
                scr.status("starting Metro...");
                const int port = metro.port.load();
                if (!start_metro(metro, c, metro.where, d.src, d.mac_dir, d.o.project, port ? port : d.o.port, d.metro_log, e)) {
                    scr.say("Metro: " + e); e.clear(); break;
                }
                if (wait_metro(metro, 300)) {
                    metro_attempts = 0;
                    app_down = 0;
                    if (d.o.open && !open_app(session, cur_probe(), metro, e)) { scr.say("couldn't reopen the app: " + e); e.clear(); }
                }
                h.metro_alive = metro.proc.alive();
                break;
            }
            case dl::Action::CheckNative:
                h.native_dirty = false;
                if (worker.joinable()) worker.join();
                worker_busy = true;
                worker = std::thread([&] { native_check(); worker_busy = false; });
                break;
            case dl::Action::OpenApp:
                app_down = 0;
                h.app_down_checks = 0;
                next_app_check = now_ms() + 10000;
                if (!open_app(session, cur_probe(), metro, e)) { scr.say("couldn't reopen the app: " + e); e.clear(); }
                else scr.say("the app had stopped; opened it again");
                break;
        }
        // The status line.
        view.metro = metro.where;
        view.port = metro.port.load();
        view.metro_state = !h.metro_alive ? "down" : metro.ready ? "ready" : "starting";
        view.app_state = !d.o.open ? "" : h.app_down_checks > 0 ? "not running" : metro.ready ? "running" : "";
        {
            std::lock_guard<std::mutex> g(probe_mu);
            view.sim_name = probe.sim_name;
            view.native = native_state;
        }
        view.mac_state = h.daemon_up ? h.mac_state : "WSM not running";
        view.synced_files = sy.files;
        view.last_sync_ms = sy.last_ms;
        scr.status(dl::status_line(view, scr.width()));
        Sleep(50);
    }
    scr.done();
    out("stopping...\n");
    watcher.stop();
    metro.stop();
    session.stop();   // ends the worker's and the app check's calls
    if (worker.joinable()) worker.join();
    if (app_check.joinable()) app_check.join();
    SetConsoleCtrlHandler(dev_ctrl, FALSE);
    return ms::kOk;
}

// ------------------------------------------------------------------ wsm dev bench

// File change -> hot update at a client registered like the app, measured from Windows: the edit is made here, the client
// runs in the Mac (where the simulator is), and its "U" line comes back on the same ssh connection for both places.
static int cmd_dev_bench(const Ctx& c, DevCtx& d) {
    Screen scr(is_console(STD_OUTPUT_HANDLE));
    if (d.src.empty()) { err("wsm dev bench: run it in the project's Windows folder (or --src): it compares Metro on Windows with Metro in the Mac\n"); return ms::kUsage; }
    if (find_node().empty()) { err("wsm dev bench: Node.js isn't on PATH on Windows\n"); return ms::kFailed; }
    if (file_kind(d.src / L"node_modules") != Kind::Dir) { err("wsm dev bench: install the dependencies on Windows first (npm install)\n"); return ms::kFailed; }
    std::error_code ec;
    fs::create_directories(c.root / L"runtime" / L"logs", ec);
    d.log_path = c.root / L"runtime" / L"logs" / widen("dev-" + d.o.project + ".log");
    d.metro_log = c.root / L"runtime" / L"logs" / widen("dev-" + d.o.project + "-metro.log");
    DevLog log;
    log.open(d.log_path);
    log.line("---- wsm dev bench " + d.o.project + " " + std::to_string(ag::now_ms()));

    std::string why, e;
    const Ready rd = ensure_ready(c, StartMode::Start, 300, is_console(STD_ERROR_HANDLE), why);
    if (rd != Ready::Yes) { err("wsm dev bench: " + why + "\n"); return exit_for(rd); }
    const KeepAwake awake(c);
    SetConsoleCtrlHandler(dev_ctrl, TRUE);

    // The file to touch.
    std::string rel = d.o.bench_file;
    if (rel.empty()) {
        std::string pkg, main_field;
        mj::Value v;
        if (read_text(d.src / L"package.json", pkg) && mj::parse(pkg, v) && v.is_obj()) main_field = v.str("main");
        rel = dl::pick_bench_file(main_field, [&](const std::string& r) { return file_kind(d.src / fs::path(widen(r))) == Kind::File; });
    }
    std::replace(rel.begin(), rel.end(), '\\', '/');
    if (rel.empty() || !dl::safe_rel(rel) || file_kind(d.src / fs::path(widen(rel))) != Kind::File) {
        err("wsm dev bench: no file to touch; name one in the app's bundle with --file (e.g. --file App.tsx)\n");
        return ms::kUsage;
    }
    const fs::path target = d.src / fs::path(widen(rel));
    const fs::path backup = fs::path(target.wstring() + L".wsmdev-bench.bak");
    std::string original;
    if (!read_shared(target, original)) { err("wsm dev bench: cannot read " + rel + "\n"); return ms::kFailed; }
    if (!write_all(backup, original)) { err("wsm dev bench: cannot write " + narrow(backup.wstring()) + "\n"); return ms::kFailed; }
    scr.say("bench: appending a comment to " + rel + " (a copy is in " + narrow(backup.filename().wstring()) + " until the end), " +
            std::to_string(d.o.runs) + " runs per place");

    Session session;
    if (!start_session(session, c, d, scr, log, e)) { err("wsm dev bench: " + e + "\n"); return ms::kFailed; }
    Sync sy;
    sy.src = d.src;
    sy.rules = load_rules(d.src);
    if (!full_sync(session, sy, false, scr, e)) { err("wsm dev bench: " + e + "\n"); return ms::kFailed; }
    auto dep = session.call("deps", "{}", 60 * 60 * 1000, [&](const std::string& l) { scr.status("Mac copy: " + l.substr(0, 100)); });
    if (!dep || !dep->boolean("ok", false)) { err("wsm dev bench: " + json_error_of(dep, "installing dependencies in the Mac") + "\n"); return ms::kFailed; }

    Watcher watcher;
    if (!watcher.start(d.src, e)) { err("wsm dev bench: " + e + "\n"); return ms::kFailed; }

    std::map<dl::Metro, std::vector<double>> samples;
    std::map<dl::Metro, std::string> bundle_line;
    bool aborted = false;
    for (dl::Metro where : {dl::Metro::Windows, dl::Metro::Mac}) {
        if (g_dev_quit.load()) { aborted = true; break; }
        const char* name = where == dl::Metro::Windows ? "Metro on Windows" : "Metro in the Mac";
        MetroRun metro;
        scr.status(std::string(name) + ": starting...");
        if (!start_metro(metro, c, where, d.src, d.mac_dir, d.o.project, d.o.port, d.metro_log, e) || !wait_metro(metro, 300)) {
            scr.say(std::string(name) + ": didn't start: " + (e.empty() ? metro.last_line : e));
            e.clear();
            continue;
        }
        // The client, in the Mac: Windows Metro through 10.0.2.2, Mac Metro on its own loopback.
        Child client;
        std::mutex cm;
        std::vector<double> arrivals;
        std::atomic<bool> client_ready{false};
        std::string client_last;
        const std::string url = where == dl::Metro::Windows ? dl::metro_url(where, metro.port) : "http://127.0.0.1:" + std::to_string(metro.port);
        if (!start_ssh(client, c, dl::helper_command({"hmr-probe", "--url", url}), [&](const std::string& l) {
                if (l == "READY") client_ready = true;
                else if (dl::parse_update(l) >= 0) { std::lock_guard<std::mutex> g(cm); arrivals.push_back(precise_ms()); }
                else { std::lock_guard<std::mutex> g(cm); client_last = l; if (l.rfind("B ", 0) == 0) bundle_line[where] = l; }
            }, e)) { scr.say(std::string(name) + ": " + e); e.clear(); continue; }
        scr.status(std::string(name) + ": the client is loading the bundle...");
        const int64_t until = now_ms() + 300000;
        while (!client_ready && now_ms() < until && client.alive() && !g_dev_quit.load()) Sleep(100);
        if (!client_ready) { scr.say(std::string(name) + ": the bench client didn't connect: " + client_last); continue; }
        for (int run = 0; run <= d.o.runs && !g_dev_quit.load(); ++run) {
            size_t before;
            { std::lock_guard<std::mutex> g(cm); before = arrivals.size(); }
            const double t0 = precise_ms();
            if (!write_all(target, original + dl::bench_marker(run))) { scr.say("cannot write " + rel); break; }
            // The sync runs as in `wsm dev`: Mac Metro needs it; with Windows Metro it runs too, as it would.
            const int64_t wait_until = now_ms() + 20000;
            double got = -1;
            while (now_ms() < wait_until && !g_dev_quit.load()) {
                std::map<std::string, bool> batch;
                bool overflow = false;
                if (watcher.take(20, batch, overflow)) { push_batch(session, sy, batch, e); e.clear(); }
                { std::lock_guard<std::mutex> g(cm); if (arrivals.size() > before) { got = arrivals[before] - t0; break; } }
                Sleep(1);
            }
            if (got < 0) scr.say(std::string(name) + ": run " + std::to_string(run) + " got no hot update in 20 s");
            else if (run > 0) samples[where].push_back(got);   // run 0 warms up Metro's transform workers
            scr.status(std::string(name) + ": run " + std::to_string(run) + "/" + std::to_string(d.o.runs) + (got >= 0 ? ": " + dl::fmt_ms(got) + " ms" : ""));
            const int64_t settle = now_ms() + 800;
            while (now_ms() < settle) {   // keep the sync moving while waiting
                std::map<std::string, bool> batch;
                bool overflow = false;
                if (watcher.take(20, batch, overflow)) { push_batch(session, sy, batch, e); e.clear(); }
                Sleep(5);
            }
        }
        client.stop(2000);
        metro.stop();
    }
    // Put the file back (and on the Mac copy, through the sync).
    write_all(target, original);
    for (int i = 0; i < 40; ++i) {
        std::map<std::string, bool> batch;
        bool overflow = false;
        if (watcher.take(20, batch, overflow)) { push_batch(session, sy, batch, e); e.clear(); }
        Sleep(10);
    }
    DeleteFileW(backup.c_str());
    watcher.stop();
    session.stop();
    scr.done();
    SetConsoleCtrlHandler(dev_ctrl, FALSE);
    if (aborted) { err("wsm dev bench: stopped\n"); return ms::kFailed; }

    dl::Bench b;
    b.project = d.o.project;
    b.when_ms = ag::now_ms();
    const auto& w = samples[dl::Metro::Windows];
    const auto& m = samples[dl::Metro::Mac];
    b.windows_ms = dl::median(w); b.windows_p90 = dl::percentile(w, 0.9); b.windows_n = static_cast<int>(w.size());
    b.mac_ms = dl::median(m); b.mac_p90 = dl::percentile(m, 0.9); b.mac_n = static_cast<int>(m.size());
    char line[256];
    out("file change -> hot update at the app's place in the Mac (ms)\n");
    out("                     n   median   p90\n");
    std::snprintf(line, sizeof line, "Metro on Windows  %4d  %7s  %5s   first bundle: %s\n", b.windows_n, dl::fmt_ms(b.windows_ms).c_str(), dl::fmt_ms(b.windows_p90).c_str(),
                  bundle_line[dl::Metro::Windows].c_str());
    out(line);
    std::snprintf(line, sizeof line, "Metro in the Mac  %4d  %7s  %5s   first bundle: %s\n", b.mac_n, dl::fmt_ms(b.mac_ms).c_str(), dl::fmt_ms(b.mac_p90).c_str(),
                  bundle_line[dl::Metro::Mac].c_str());
    out(line);
    out("(first bundle: B <HTTP status> <bytes> <ms to download the whole bundle>)\n");
    const dl::Bench parsed = dl::parse_bench(dl::bench_json(b));
    if (!parsed.ok) { err("wsm dev bench: not enough runs in both places to decide; nothing saved\n"); return ms::kFailed; }
    const fs::path cfg = c.root / L"runtime" / L"config" / L"dev-bench.json";
    fs::create_directories(cfg.parent_path(), ec);
    if (!write_all(cfg, dl::bench_json(b) + "\n")) { err("wsm dev bench: cannot write " + narrow(cfg.wstring()) + "\n"); return ms::kFailed; }
    dl::MetroInput mi;
    mi.windows_src = true;
    mi.windows_node = true;
    mi.bench = parsed;
    const dl::MetroChoice ch = dl::choose_metro(mi);
    out(std::string("wsm dev will run Metro ") + (ch.metro == dl::Metro::Windows ? "on Windows" : "in the Mac") + " on this PC: " + ch.why +
        "\n(saved in " + narrow(cfg.wstring()) + "; --metro overrides it)\n");
    return ms::kOk;
}

static int cmd_dev(const Ctx& c, const std::vector<std::string>& a) {
    DevCtx d;
    std::string e;
    if (!a.empty() && (a[0] == "--help" || a[0] == "-h" || a[0] == "help")) { out(dl::usage()); return ms::kOk; }
    if (!dl::parse_args(a, d.o, e)) { err("wsm dev: " + e + "\n" + dl::usage()); return ms::kUsage; }
    if (!resolve_project(d, e)) { err("wsm dev: " + e + "\n"); return ms::kUsage; }
    if (!have_ssh(c)) return ms::kNoMac;
    const int64_t t0 = ag::now_ms();
    const int rc = d.o.verb == "bench" ? cmd_dev_bench(c, d) : cmd_dev_run(c, d);
    record(c, d.o.verb == "bench" ? "dev bench" : "dev", d.o.project, rc == 0, t0);
    return rc;
}
