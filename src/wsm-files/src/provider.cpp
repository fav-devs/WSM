// wsmfs provider: Windows Cloud Files API on top of the SFTP client. See docs/mac-files.md.
#include "provider.hpp"
#include "sync_root.hpp"
#include "wsmfs/name_map.hpp"
#include <windows.h>
#include <cfapi.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <fstream>

#ifndef CF_SIZE_OF_OP_PARAM
#define CF_SIZE_OF_OP_PARAM(field) (FIELD_OFFSET(CF_OPERATION_PARAMETERS, field) + RTL_FIELD_SIZE(CF_OPERATION_PARAMETERS, field))
#endif

namespace wsmfs {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// ---- logging (never logs file contents; paths are logged, which is the point of a log) ----------
static std::mutex g_log_mu; static fs::path g_log_path; static bool g_echo = false;
void set_log_file(const fs::path& p, bool echo) {
    std::lock_guard<std::mutex> l(g_log_mu); g_log_path = p; g_echo = echo;
    std::error_code ec; fs::create_directories(p.parent_path(), ec);
    if (fs::exists(p, ec) && fs::file_size(p, ec) > 5u << 20) fs::remove(p, ec);
}
void logf(const char* fmt, ...) {
    char buf[2048]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    SYSTEMTIME t; GetLocalTime(&t);
    char line[2200]; snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
    std::lock_guard<std::mutex> l(g_log_mu);
    if (g_echo) fputs(line, stderr);
    if (!g_log_path.empty()) { std::ofstream f(g_log_path, std::ios::app | std::ios::binary); f << line; }
}

// ---- helpers ------------------------------------------------------------------------------------
namespace {
constexpr NTSTATUS ST_OK = 0, ST_NETWORK = (NTSTATUS)0xC000CF11, ST_UNSUCCESSFUL = (NTSTATUS)0xC000CF12, ST_NOT_IN_SYNC = (NTSTATUS)0xC000CF08,
                   ST_NOT_SUPPORTED = (NTSTATUS)0xC000CF0A, ST_DIR_NOT_EMPTY = (NTSTATUS)0xC0000101, ST_ACCESS = (NTSTATUS)0xC0000022,
                   ST_NOT_FOUND = (NTSTATUS)0xC0000034, ST_EXISTS = (NTSTATUS)0xC0000035, ST_RESOURCES = (NTSTATUS)0xC000CF10;
constexpr uint64_t kAlign = 4096, kStage = 1u << 20, kMaxWindow = 64ull << 20;

NTSTATUS to_status(int code) {
    if (code == OK) return ST_OK;
    if (is_connection_error(code) || code == CANCELLED) return ST_NETWORK;
    if (code == NO_SUCH_FILE) return ST_NOT_FOUND;
    if (code == PERMISSION_DENIED) return ST_ACCESS;
    if (code == TOO_LARGE) return ST_RESOURCES;
    return ST_UNSUCCESSFUL;
}
std::wstring lower(const std::wstring& s) { return fold_key(s); }
LARGE_INTEGER unix_to_li(uint32_t t) { LARGE_INTEGER l; l.QuadPart = (int64_t(t) + 11644473600ll) * 10000000ll; return l; }
uint32_t ft_to_unix(const FILETIME& f) { uint64_t v = (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; return v < 116444736000000000ull ? 0 : uint32_t((v - 116444736000000000ull) / 10000000ull); }

#pragma pack(push, 1)
struct Identity { uint32_t magic = 0x31534657; uint8_t flags = 0; uint64_t size = 0; uint32_t mtime = 0; };   // "WFS1"
#pragma pack(pop)
enum : uint8_t { ID_DIR = 1, ID_LINK = 2 };
bool parse_identity(const void* p, ULONG n, Identity& out) {
    if (!p || n != sizeof(Identity)) return false;
    memcpy(&out, p, sizeof out);
    return out.magic == 0x31534657;
}
Identity make_identity(const Attrs& a, bool link) {
    Identity i; i.flags = (a.is_dir() ? ID_DIR : 0) | (link ? ID_LINK : 0); i.size = a.is_dir() ? 0 : a.size; i.mtime = a.mtime; return i;
}

std::string join(const std::string& a, const std::string& b) { return a == "/" ? "/" + b : a + "/" + b; }
std::wstring last_component(const std::wstring& rel) { size_t p = rel.find_last_of(L'\\'); return p == std::wstring::npos ? rel : rel.substr(p + 1); }
std::wstring parent_rel(const std::wstring& rel) { size_t p = rel.find_last_of(L'\\'); return p == std::wstring::npos ? L"" : rel.substr(0, p); }
std::vector<std::wstring> split_rel(const std::wstring& rel) {
    std::vector<std::wstring> v; size_t s = 0;
    while (s <= rel.size()) { size_t e = rel.find(L'\\', s); if (e == std::wstring::npos) e = rel.size(); if (e > s) v.push_back(rel.substr(s, e - s)); s = e + 1; }
    return v;
}
// Windows component -> remote name; empty if it could not be a single safe POSIX component.
std::string remote_component(const std::wstring& local) {
    std::string r = local_to_remote_name(local);
    if (r.empty() || r == "." || r == ".." || r.find('/') != std::string::npos || r.find('\0') != std::string::npos || r.size() > 1023) return {};
    return r;
}
bool is_ignored_local_name(const std::wstring& n) {
    std::wstring l = lower(n);
    if (l.rfind(L".wsmfs-", 0) == 0 && l.size() > 4 && l.compare(l.size() - 4, 4, L".tmp") == 0) return true;
    return l == L"desktop.ini" || l == L"thumbs.db" || l == L".ds_store";
}
std::string conflict_name(const std::string& name) {
    SYSTEMTIME t; GetLocalTime(&t);
    char stamp[64]; snprintf(stamp, sizeof stamp, " (conflict WSM-Windows %04d%02d%02d-%02d%02d%02d)", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return name + stamp;
    return name.substr(0, dot) + stamp + name.substr(dot);
}
std::string random_hex() { static std::atomic<uint32_t> n{GetTickCount()}; char b[32]; snprintf(b, sizeof b, "%08x%04x", n.fetch_add(0x9E3779B1u), GetCurrentProcessId() & 0xFFFF); return b; }

HRESULT exec(const CF_CALLBACK_INFO* info, CF_OPERATION_TYPE type, CF_OPERATION_PARAMETERS& p) {
    CF_OPERATION_INFO oi{}; oi.StructSize = sizeof oi; oi.Type = type; oi.ConnectionKey = info->ConnectionKey;
    oi.TransferKey = info->TransferKey; oi.RequestKey = info->RequestKey;
    return CfExecute(&oi, &p);
}
}  // namespace

// ---- Provider core -------------------------------------------------------------------------------
Provider::Provider(Config c) : cfg_(std::move(c)) {
    SshOptions o = cfg_.ssh;
    ClientOptions co; co.window = cfg_.window;
    session_ = std::make_unique<Session>([o] { return spawn_ssh_sftp(o); }, co);
}
Provider::~Provider() { stop(); }

std::wstring Provider::rel_from_normalized(const wchar_t* n) const {
    std::wstring p = n ? n : L"";
    if (p.size() < root_norm_.size() || lower(p.substr(0, root_norm_.size())) != lower(root_norm_)) return L"\x01invalid";
    std::wstring rel = p.substr(root_norm_.size());
    while (!rel.empty() && rel.front() == L'\\') rel.erase(0, 1);
    return rel;
}

void Provider::suppress(const std::wstring& rel) { std::lock_guard<std::mutex> l(mu_); suppressed_[lower(rel)] = Clock::now() + std::chrono::seconds(5); }
bool Provider::suppressed(const std::wstring& rel) {
    std::lock_guard<std::mutex> l(mu_);
    auto now = Clock::now();
    for (auto it = suppressed_.begin(); it != suppressed_.end();) it = it->second < now ? suppressed_.erase(it) : std::next(it);
    return suppressed_.count(lower(rel)) != 0;
}
void Provider::queue_local(const std::wstring& rel, int delay_ms) {
    std::lock_guard<std::mutex> l(mu_); pending_[rel] = Clock::now() + std::chrono::milliseconds(delay_ms);
}
void Provider::touch_dir(const std::wstring& rel) {
    std::lock_guard<std::mutex> l(mu_); auto it = dirs_.find(rel); if (it != dirs_.end()) it->second.last_activity = Clock::now();
}
void Provider::remote_dir_changed(const std::string& guest_dir) {
    // Future fsevents push: mark the matching folder due for refresh. (No producer yet.)
    std::lock_guard<std::mutex> l(mu_);
    for (auto& [rel, st] : dirs_) { (void)rel; (void)guest_dir; st.last_relist = Clock::time_point{}; st.last_activity = Clock::now(); }
}

// Resolve a Windows-relative path to a guest path. Every intermediate component must be a real
// directory (symlinks are never traversed, so the path cannot leave the guest root); names are matched
// case/normalization-insensitively because Windows may differ from what the guest stores.
int Provider::resolve_remote(Client& c, const std::wstring& rel, bool final_may_be_missing, bool allow_final_symlink, std::string& out, Attrs* attrs) {
    std::string cur = cfg_.guest_root;
    auto comps = split_rel(rel);
    for (size_t i = 0; i < comps.size(); ++i) {
        bool last = i + 1 == comps.size();
        std::string raw = remote_component(comps[i]);
        if (raw.empty()) return PERMISSION_DENIED;
        std::string cand = join(cur, raw);
        Attrs a; int rc = c.lstat(cand, a);
        if (rc == NO_SUCH_FILE) {
            std::vector<DirEntry> ents; int lr = list_guest(c, cur, ents);
            if (lr) return lr;
            std::wstring want = lower(comps[i]); std::string found;
            for (auto& e : ents) {
                std::wstring w; if (!utf8_to_utf16(e.name, w)) continue;
                if (lower(escape_component(to_nfc(w))) == want) { found = e.name; break; }
            }
            if (found.empty()) {
                if (last && final_may_be_missing) { out = cand; if (attrs) *attrs = Attrs{}; return NO_SUCH_FILE; }
                return NO_SUCH_FILE;
            }
            cand = join(cur, found); rc = c.lstat(cand, a);
        }
        if (rc) return rc;
        if (a.is_link() && !(last && allow_final_symlink)) return PERMISSION_DENIED;
        if (!last && !a.is_dir()) return NO_SUCH_FILE;
        cur = cand; if (attrs) *attrs = a;
    }
    out = cur;
    if (comps.empty() && attrs) { int rc = c.lstat(cur, *attrs); if (rc) return rc; }
    return OK;
}

int Provider::list_guest(Client& c, const std::string& dir, std::vector<DirEntry>& out) {
    if (dir != cfg_.guest_root) return c.listdir(dir, out);
    // Guest root: plain `find` + `stat` over ssh, excluding network-mount names, instead of READDIR.
    if (dir.find('\'') != std::string::npos) return PERMISSION_DENIED;
    // (find would lstat the wedged mount itself; shell globbing does not touch entries.)
    std::string skip;
    for (auto& n : cfg_.guest_skip_names) { if (n.find_first_of("'\" |;$&*?") != std::string::npos) return PERMISSION_DENIED; skip += (skip.empty() ? "" : "|") + n; }
    std::string cmd = "cd '" + dir + "' && /bin/sh -c 'set --; for f in * .[!.]* ..?*; do " +
                      (skip.empty() ? std::string() : "case \"$f\" in " + skip + ") continue;; esac; ") +
                      "[ -L \"$f\" ] || [ -e \"$f\" ] || continue; set -- \"$@\" \"$f\"; done; [ $# -gt 0 ] && exec /usr/bin/stat -f \"%p|%z|%m|%Y|%N\" -- \"$@\"'";
    std::string text;
    int rc = ssh_exec(cfg_.ssh, cmd, text, 15000);
    if (rc) return rc;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos); if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos); pos = eol + 1;
        size_t f[4], from = 0; bool ok = true;
        for (int i = 0; i < 4; ++i) { f[i] = line.find('|', from); if (f[i] == std::string::npos) { ok = false; break; } from = f[i] + 1; }
        if (!ok) continue;
        DirEntry e; e.name = line.substr(f[3] + 1);
        if (e.name.rfind("./", 0) == 0) e.name.erase(0, 2);
        if (e.name.empty() || e.name.find('/') != std::string::npos) continue;
        e.attrs.flags = ATTR_SIZE | ATTR_PERMISSIONS | ATTR_ACMODTIME;
        e.attrs.perm = uint32_t(strtoul(line.substr(0, f[0]).c_str(), nullptr, 8));
        e.attrs.size = strtoull(line.substr(f[0] + 1, f[1] - f[0] - 1).c_str(), nullptr, 10);
        e.attrs.mtime = e.attrs.atime = uint32_t(strtoul(line.substr(f[1] + 1, f[2] - f[1] - 1).c_str(), nullptr, 10));
        e.longname = line.substr(f[2] + 1, f[3] - f[2] - 1);       // symlink target, if any
        if (out.size() >= kMaxDirEntries) return TOO_LARGE;
        out.push_back(std::move(e));
    }
    return OK;
}

int Provider::list_mapped(Client& c, const std::string& remote_dir, size_t local_dir_len, std::vector<Entry>& out) {
    std::vector<DirEntry> ents;
    if (int rc = list_guest(c, remote_dir, ents)) return rc;
    std::vector<std::string> names; names.reserve(ents.size());
    for (auto& e : ents) names.push_back(e.name);
    auto mapped = map_directory(names, local_dir_len);
    for (size_t i = 0; i < mapped.size(); ++i) {
        auto& m = mapped[i];
        if (m.skip != SkipReason::None) {
            if (m.skip != SkipReason::Hidden) {
                std::string key = remote_dir + "/" + m.remote;
                std::lock_guard<std::mutex> l(mu_);
                if (logged_skips_.size() < 10000 && logged_skips_.insert(key).second) logf("skip %s (%s)", key.c_str(), skip_reason_name(m.skip));
            }
            continue;
        }
        Entry e; e.remote = m.remote; e.local = m.local; e.a = ents[i].attrs;
        if (e.a.is_link()) {
            // Links are shown only if they point at a regular file inside the guest root, read-only.
            Attrs t; std::string real;
            std::string full = join(remote_dir, m.remote);
            {   // never stat() through a link into a network mount: it can block the whole sftp session
                std::string target = ents[i].longname;
                if (target.empty() && c.readlink(full, target)) target.clear();
                if (target.empty() || target[0] != '/') target = join(remote_dir, target);
                bool in_mount = false;
                for (auto& n : cfg_.guest_skip_names) { std::string pre = join(cfg_.guest_root, n); if (target == pre || target.rfind(pre + "/", 0) == 0) in_mount = true; }
                if (in_mount) {
                    std::lock_guard<std::mutex> l(mu_);
                    if (logged_skips_.insert(full).second) logf("skip symlink %s (points into a network mount)", full.c_str());
                    continue;
                }
            }
            if (c.stat(full, t) || !t.is_reg() || c.realpath(full, real) || real.compare(0, cfg_.guest_root.size() + 1, cfg_.guest_root + "/") != 0) {
                std::string key = full;
                std::lock_guard<std::mutex> l(mu_);
                if (logged_skips_.insert(key).second) logf("skip symlink %s (not a regular file inside %s)", key.c_str(), cfg_.guest_root.c_str());
                continue;
            }
            e.a = t; e.symlink = true;
        }
        if (!e.a.is_dir() && !e.a.is_reg()) {   // sockets, fifos, devices
            std::lock_guard<std::mutex> l(mu_);
            std::string key = join(remote_dir, m.remote);
            if (logged_skips_.insert(key).second) logf("skip %s (special file)", key.c_str());
            continue;
        }
        if (!e.a.has_time()) e.a.mtime = 0;
        out.push_back(std::move(e));
    }
    return OK;
}

static void fill_placeholder(const Entry& e, Identity& id, CF_PLACEHOLDER_CREATE_INFO& p) {
    id = make_identity(e.a, e.symlink);
    p = CF_PLACEHOLDER_CREATE_INFO{};
    p.RelativeFileName = e.local.c_str();
    LARGE_INTEGER t = unix_to_li(e.a.mtime);
    p.FsMetadata.BasicInfo.CreationTime = t; p.FsMetadata.BasicInfo.LastWriteTime = t; p.FsMetadata.BasicInfo.LastAccessTime = t; p.FsMetadata.BasicInfo.ChangeTime = t;
    p.FsMetadata.BasicInfo.FileAttributes = e.a.is_dir() ? FILE_ATTRIBUTE_DIRECTORY : (e.symlink ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL);
    p.FsMetadata.FileSize.QuadPart = e.a.is_dir() ? 0 : int64_t(e.a.size);
    p.FileIdentity = &id; p.FileIdentityLength = sizeof(Identity);
    p.Flags = CF_PLACEHOLDER_CREATE_FLAG_MARK_IN_SYNC;
}

// ---- callbacks -----------------------------------------------------------------------------------
struct Provider::Cb {
    static Provider* self(const CF_CALLBACK_INFO* i) { return static_cast<Provider*>(i->CallbackContext); }
    static void CALLBACK fetch_placeholders(const CF_CALLBACK_INFO* i, const CF_CALLBACK_PARAMETERS* p) { self(i)->on_fetch_placeholders(i, p); }
    static void CALLBACK fetch_data(const CF_CALLBACK_INFO* i, const CF_CALLBACK_PARAMETERS* p) { self(i)->on_fetch_data(i, p); }
    static void CALLBACK cancel_fetch(const CF_CALLBACK_INFO* i, const CF_CALLBACK_PARAMETERS* p) { self(i)->on_cancel_fetch(i, p); }
    static void CALLBACK notify_delete(const CF_CALLBACK_INFO* i, const CF_CALLBACK_PARAMETERS* p) { self(i)->on_delete(i, p); }
    static void CALLBACK notify_rename(const CF_CALLBACK_INFO* i, const CF_CALLBACK_PARAMETERS* p) { self(i)->on_rename(i, p); }
};

void Provider::on_fetch_placeholders(const void* vi, const void*) {
    auto* info = static_cast<const CF_CALLBACK_INFO*>(vi);
    std::wstring rel = rel_from_normalized(info->NormalizedPath);
    auto fail = [&](NTSTATUS st) {
        CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(TransferPlaceholders);
        op.TransferPlaceholders.CompletionStatus = st; op.TransferPlaceholders.PlaceholderTotalCount.QuadPart = 0;
        exec(info, CF_OPERATION_TYPE_TRANSFER_PLACEHOLDERS, op);
    };
    if (rel == L"\x01invalid") { fail(ST_UNSUCCESSFUL); return; }
    auto t0 = Clock::now();
    std::vector<Entry> entries; Attrs dir_attrs{};
    size_t local_dir_len = cfg_.root.wstring().size() + (rel.empty() ? 0 : rel.size() + 1);
    int rc = session_->run([&](Client& c) {
        std::string rd;
        if (int r = resolve_remote(c, rel, false, false, rd, &dir_attrs)) return r;
        if (!dir_attrs.is_dir()) return int(NO_SUCH_FILE);
        entries.clear();
        return list_mapped(c, rd, local_dir_len, entries);
    });
    if (rc) { logf("list %ls failed: %s", rel.c_str(), code_name(rc)); last_error_ = code_name(rc); fail(to_status(rc)); return; }
    std::vector<Identity> ids(entries.size()); std::vector<CF_PLACEHOLDER_CREATE_INFO> ph(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) fill_placeholder(entries[i], ids[i], ph[i]);
    CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(TransferPlaceholders);
    op.TransferPlaceholders.Flags = CF_OPERATION_TRANSFER_PLACEHOLDERS_FLAG_DISABLE_ON_DEMAND_POPULATION;
    op.TransferPlaceholders.CompletionStatus = ST_OK;
    op.TransferPlaceholders.PlaceholderTotalCount.QuadPart = int64_t(ph.size());
    op.TransferPlaceholders.PlaceholderArray = ph.empty() ? nullptr : ph.data();
    op.TransferPlaceholders.PlaceholderCount = DWORD(ph.size());
    HRESULT hr = exec(info, CF_OPERATION_TYPE_TRANSFER_PLACEHOLDERS, op);
    n_listed_ += ph.size();
    {
        std::lock_guard<std::mutex> l(mu_);
        DirState& d = dirs_[rel]; d.known = true; d.mtime = dir_attrs.mtime; d.size = dir_attrs.size;
        d.last_relist = d.last_activity = Clock::now();
    }
    logf("listed %ls: %zu entries in %lld ms (hr=0x%08lX)", rel.empty() ? L"\\" : rel.c_str(), ph.size(),
         (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count(), (unsigned long)hr);
}

void Provider::on_cancel_fetch(const void* vi, const void* vp) {
    auto* info = static_cast<const CF_CALLBACK_INFO*>(vi); auto* p = static_cast<const CF_CALLBACK_PARAMETERS*>(vp);
    std::wstring rel = rel_from_normalized(info->NormalizedPath);
    uint64_t off = uint64_t(p->Cancel.FetchData.FileOffset.QuadPart), end = off + uint64_t(p->Cancel.FetchData.Length.QuadPart);
    std::lock_guard<std::mutex> l(mu_);
    for (auto& j : jobs_) if (lower(j.rel) == lower(rel) && off < j.end && end > j.off) j.cancel->store(true);
}

void Provider::on_fetch_data(const void* vi, const void* vp) {
    auto* info = static_cast<const CF_CALLBACK_INFO*>(vi); auto* p = static_cast<const CF_CALLBACK_PARAMETERS*>(vp);
    std::wstring rel = rel_from_normalized(info->NormalizedPath);
    const uint64_t size = uint64_t(info->FileSize.QuadPart);
    uint64_t req_off = uint64_t(p->FetchData.RequiredFileOffset.QuadPart), req_end = req_off + uint64_t(p->FetchData.RequiredLength.QuadPart);
    uint64_t opt_end = uint64_t(p->FetchData.OptionalFileOffset.QuadPart) + uint64_t(p->FetchData.OptionalLength.QuadPart);
    if (req_end > size) req_end = size;
    uint64_t start = req_off / kAlign * kAlign;
    uint64_t end = std::max(req_end, std::min(opt_end, size));
    if (end - start > kMaxWindow) end = std::max(req_end, start + kMaxWindow);
    if (end < size) end = (end + kAlign - 1) / kAlign * kAlign;
    if (end > size) end = size;

    auto fail_range = [&](uint64_t from, NTSTATUS st) {
        uint64_t a = from / kAlign * kAlign; uint64_t len = req_end > a ? req_end - a : 0;
        if (req_end < size) len = (len + kAlign - 1) / kAlign * kAlign;
        if (!len) { a = start; len = std::min<uint64_t>(kAlign, size - std::min(size, a)); }
        CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(TransferData);
        op.TransferData.CompletionStatus = st; op.TransferData.Buffer = nullptr;
        op.TransferData.Offset.QuadPart = int64_t(a); op.TransferData.Length.QuadPart = int64_t(len);
        exec(info, CF_OPERATION_TYPE_TRANSFER_DATA, op);
    };
    Identity id; bool have_id = parse_identity(info->FileIdentity, info->FileIdentityLength, id);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    { std::lock_guard<std::mutex> l(mu_); jobs_.push_back({rel, start, end, cancel}); }
    // Producer (SFTP reads, pipelined) and consumer (CfExecute TRANSFER_DATA) run on separate threads so
    // neither stalls the other; the queue is bounded so memory stays small.
    struct XferQ { std::mutex m; std::condition_variable cv; std::deque<std::vector<char>> q; size_t bytes = 0; bool closed = false, failed = false; } xq;
    constexpr size_t kQueueMax = 16u << 20;
    std::atomic<uint64_t> done_a{start};     // bytes accepted by Windows
    uint64_t pushed = start;                 // next byte to hand to the writer
    std::vector<char> stage; stage.reserve(kStage + kReadChunk);
    std::thread writer([&] {
        for (;;) {
            std::vector<char> blk;
            {
                std::unique_lock<std::mutex> lk(xq.m);
                xq.cv.wait(lk, [&] { return !xq.q.empty() || xq.closed; });
                if (xq.q.empty()) return;
                blk = std::move(xq.q.front()); xq.q.pop_front(); xq.bytes -= blk.size(); xq.cv.notify_all();
                if (xq.failed) continue;           // after a failure just drain
            }
            CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(TransferData);
            op.TransferData.CompletionStatus = ST_OK; op.TransferData.Buffer = blk.data();
            op.TransferData.Offset.QuadPart = int64_t(done_a.load()); op.TransferData.Length.QuadPart = int64_t(blk.size());
            HRESULT hr = exec(info, CF_OPERATION_TYPE_TRANSFER_DATA, op);
            if (FAILED(hr)) {
                logf("TRANSFER_DATA failed 0x%08lX at %llu", (unsigned long)hr, (unsigned long long)done_a.load());
                std::lock_guard<std::mutex> lk(xq.m); xq.failed = true; xq.cv.notify_all(); continue;
            }
            done_a += blk.size();
            LARGE_INTEGER comp; comp.QuadPart = int64_t(done_a.load()); CfReportProviderProgress(info->ConnectionKey, info->TransferKey, info->FileSize, comp);
        }
    });
    auto push = [&](bool final_flush) -> bool {
        size_t n = final_flush ? stage.size() : stage.size() / kAlign * kAlign;
        if (!n) return true;
        std::vector<char> blk(stage.begin(), stage.begin() + n); stage.erase(stage.begin(), stage.begin() + n);
        std::unique_lock<std::mutex> lk(xq.m);
        xq.cv.wait(lk, [&] { return xq.bytes < kQueueMax || xq.failed; });
        if (xq.failed) return false;
        xq.bytes += n; xq.q.push_back(std::move(blk)); pushed += n; xq.cv.notify_all();
        return true;
    };
    NTSTATUS result = ST_OK; int rc = OK;
    auto t0 = Clock::now();
    rc = session_->run([&](Client& c) -> int {
        stage.clear();      // restart-safe: begin again from the first byte not yet handed to the writer
        std::string rpath; Attrs a;
        if (int r = resolve_remote(c, rel, false, true, rpath, &a)) return r;
        if (a.is_dir()) return int(NO_SUCH_FILE);
        if (a.is_link()) {
            std::string real; Attrs t;
            if (c.stat(rpath, t) || !t.is_reg()) return int(PERMISSION_DENIED);
            if (c.realpath(rpath, real) || real.compare(0, cfg_.guest_root.size() + 1, cfg_.guest_root + "/") != 0) return int(PERMISSION_DENIED);
            a = t;
        }
        if (a.size != size || (have_id && a.mtime != id.mtime)) { result = ST_NOT_IN_SYNC; return OK; }
        std::string h;
        if (int r = c.open(rpath, OPEN_READ, Attrs{}, h)) return r;
        int rr = c.read_range(h, pushed, end - pushed, [&](uint64_t off, const char* d, size_t n) {
            if (cancel->load()) return false;
            if (off != pushed + stage.size()) return false;
            stage.insert(stage.end(), d, d + n);
            if (stage.size() >= kStage) { if (!push(false)) return false; }
            return true;
        });
        c.close(h);
        if (rr == OK || rr == END_OF_FILE) { if (pushed + stage.size() >= end || end == size) { if (!push(true)) return OK; } }
        return rr == END_OF_FILE ? OK : rr;
    });
    { std::lock_guard<std::mutex> lk(xq.m); xq.closed = true; xq.cv.notify_all(); }
    writer.join();
    const uint64_t done = done_a.load();
    const bool xfer_failed = xq.failed;
    { std::lock_guard<std::mutex> l(mu_); jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const Job& j) { return j.cancel == cancel; }), jobs_.end()); }
    if (cancel->load()) { logf("hydrate cancelled %ls", rel.c_str()); return; }
    if (xfer_failed) return;                              // Windows refused data (file closed etc.)
    if (result == ST_NOT_IN_SYNC) {
        logf("hydrate %ls refused: remote changed since it was listed; refreshing folder", rel.c_str());
        { std::lock_guard<std::mutex> l(mu_); auto it = dirs_.find(parent_rel(rel)); if (it != dirs_.end()) it->second.last_relist = Clock::time_point{}; }
        fail_range(done, ST_NOT_IN_SYNC); return;
    }
    if (rc != OK || done < req_end) {
        logf("hydrate %ls failed: %s (delivered %llu of %llu)", rel.c_str(), code_name(rc ? rc : FAILURE), (unsigned long long)done, (unsigned long long)req_end);
        last_error_ = code_name(rc ? rc : FAILURE);
        fail_range(done, to_status(rc ? rc : FAILURE)); return;
    }
    ++n_hydrated_;
    double ms = double(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
    logf("hydrated %ls [%llu..%llu) in %.0f ms (%.1f MB/s)", rel.c_str(), (unsigned long long)start, (unsigned long long)done, ms, ms > 0 ? double(done - start) / 1048.576 / ms : 0.0);
}

void Provider::on_delete(const void* vi, const void* vp) {
    auto* info = static_cast<const CF_CALLBACK_INFO*>(vi); auto* p = static_cast<const CF_CALLBACK_PARAMETERS*>(vp);
    std::wstring rel = rel_from_normalized(info->NormalizedPath);
    bool is_dir = (p->Delete.Flags & CF_CALLBACK_DELETE_FLAG_IS_DIRECTORY) != 0;
    NTSTATUS st = ST_OK;
    Identity id;
    if (rel != L"\x01invalid" && !rel.empty() && !suppressed(rel) && parse_identity(info->FileIdentity, info->FileIdentityLength, id)) {
        int rc = session_->run([&](Client& c) -> int {
            std::string rp; Attrs a;
            int r = resolve_remote(c, rel, false, true, rp, &a);
            if (r == NO_SUCH_FILE) return OK;                     // already gone on the Mac
            if (r) return r;
            if (a.is_dir()) {
                r = c.rmdir(rp);
                if (r == FAILURE) {   // not empty: only Mac metadata may be removed implicitly
                    std::vector<DirEntry> ents; if (int lr = c.listdir(rp, ents)) return lr;
                    for (auto& e : ents) if (!is_mac_metadata_name(e.name)) return int(FAILURE);
                    for (auto& e : ents) { Attrs ea; if (!c.lstat(join(rp, e.name), ea) && ea.is_dir()) return int(FAILURE); c.remove(join(rp, e.name)); }
                    r = c.rmdir(rp);
                }
                return r;
            }
            // The placeholder records the size and time of the Mac file it was made from. If the Mac's file changed since (a
            // re-list hasn't caught up yet), deleting it would remove a newer version nobody on Windows has seen: refuse.
            if (!(id.flags & (ID_DIR | ID_LINK)) && (a.size != id.size || a.mtime != id.mtime)) return int(FAILURE);
            return c.remove(rp);
        }, false);
        st = rc == FAILURE && is_dir ? ST_DIR_NOT_EMPTY : to_status(rc);
        logf("delete %ls -> %s", rel.c_str(), code_name(rc));
        if (rc == OK) { std::lock_guard<std::mutex> l(mu_); dirs_.erase(rel); }
    }
    CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(AckDelete); op.AckDelete.CompletionStatus = st;
    exec(info, CF_OPERATION_TYPE_ACK_DELETE, op);
}

void Provider::on_rename(const void* vi, const void* vp) {
    auto* info = static_cast<const CF_CALLBACK_INFO*>(vi); auto* p = static_cast<const CF_CALLBACK_PARAMETERS*>(vp);
    std::wstring rel = rel_from_normalized(info->NormalizedPath);
    NTSTATUS st = ST_OK;
    Identity id;
    bool synced = rel != L"\x01invalid" && !rel.empty() && parse_identity(info->FileIdentity, info->FileIdentityLength, id);
    std::wstring target = p->Rename.TargetPath ? p->Rename.TargetPath : L"";
    bool in_scope = (p->Rename.Flags & CF_CALLBACK_RENAME_FLAG_TARGET_IN_SCOPE) != 0;
    if (synced && !suppressed(rel)) {
        if (!in_scope) {
            // Moving out of the sync root: only the Recycle Bin (== delete) is accepted; anything else is refused
            // so a move can never delete the Mac copy by accident. Copy instead.
            if (lower(target).find(L"\\$recycle.bin\\") != std::wstring::npos) {
                int rc = session_->run([&](Client& c) -> int {
                    std::string rp; Attrs a; int r = resolve_remote(c, rel, false, true, rp, &a);
                    if (r == NO_SUCH_FILE) return OK; if (r) return r;
                    return a.is_dir() ? c.rmdir(rp) : c.remove(rp);
                }, false);
                st = to_status(rc); logf("recycle %ls -> %s", rel.c_str(), code_name(rc));
            } else { st = ST_NOT_SUPPORTED; logf("refused move of %ls out of the Mac folder (copy instead)", rel.c_str()); }
        } else {
            std::wstring new_rel = rel_from_normalized(target.c_str());
            if (new_rel == L"\x01invalid" || new_rel.empty()) st = ST_UNSUCCESSFUL;
            else {
                int rc = session_->run([&](Client& c) -> int {
                    std::string from, to_parent; Attrs a;
                    if (int r = resolve_remote(c, rel, false, true, from, &a)) return r;
                    if (int r = resolve_remote(c, parent_rel(new_rel), false, false, to_parent, &a)) return r;
                    std::string nn = remote_component(last_component(new_rel));
                    if (nn.empty()) return int(PERMISSION_DENIED);
                    std::string to = join(to_parent, nn);
                    bool same_dir_case_only = parent_rel(rel) == parent_rel(new_rel) && lower(last_component(rel)) == lower(last_component(new_rel));
                    return c.rename(from, to, same_dir_case_only);   // never overwrites an unrelated remote file
                }, false);
                st = rc == FAILURE ? ST_EXISTS : to_status(rc);
                logf("rename %ls -> %ls : %s", rel.c_str(), new_rel.c_str(), code_name(rc));
                if (rc == OK) { std::lock_guard<std::mutex> l(mu_); dirs_.erase(rel); }
            }
        }
    }
    CF_OPERATION_PARAMETERS op{}; op.ParamSize = CF_SIZE_OF_OP_PARAM(AckRename); op.AckRename.CompletionStatus = st;
    exec(info, CF_OPERATION_TYPE_ACK_RENAME, op);
}

// ---- start / stop --------------------------------------------------------------------------------
bool Provider::start(std::wstring& err) {
    std::error_code ec;
    fs::create_directories(cfg_.root, ec);
    if (ec) { err = L"cannot create " + cfg_.root.wstring(); return false; }
    std::wstring full = fs::absolute(cfg_.root).wstring();
    while (full.size() > 3 && (full.back() == L'\\' || full.back() == L'/')) full.pop_back();
    cfg_.root = full;
    root_norm_ = full.size() > 2 && full[1] == L':' ? full.substr(2) : full;
    if (!register_sync_root(cfg_.root, cfg_.icon, L"WSM Mac", sync_id_, err)) return false;
    CF_CALLBACK_REGISTRATION cbs[] = {
        {CF_CALLBACK_TYPE_FETCH_DATA, Cb::fetch_data}, {CF_CALLBACK_TYPE_CANCEL_FETCH_DATA, Cb::cancel_fetch},
        {CF_CALLBACK_TYPE_FETCH_PLACEHOLDERS, Cb::fetch_placeholders}, {CF_CALLBACK_TYPE_NOTIFY_DELETE, Cb::notify_delete},
        {CF_CALLBACK_TYPE_NOTIFY_RENAME, Cb::notify_rename}, CF_CALLBACK_REGISTRATION_END};
    CF_CONNECTION_KEY key{};
    HRESULT hr = CfConnectSyncRoot(cfg_.root.c_str(), cbs, this, CF_CONNECT_FLAG_REQUIRE_FULL_FILE_PATH, &key);
    if (FAILED(hr)) { err = L"CfConnectSyncRoot failed 0x" + std::to_wstring(unsigned(hr)); unregister_sync_root(cfg_.root, sync_id_); return false; }
    conn_key_ = key.Internal;
    stop_ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dir_handle_ = CreateFileW(cfg_.root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    running_ = true;
    watcher_ = std::thread([this] { watcher_loop(); });
    uploader_ = std::thread([this] { uploader_loop(); });
    poller_ = std::thread([this] { poller_loop(); });
    logf("mounted %ls (sync root %ls)", cfg_.root.c_str(), sync_id_.c_str());
    return true;
}

void Provider::stop() {
    if (!running_.exchange(false)) return;
    SetEvent(stop_ev_);
    if (dir_handle_ != INVALID_HANDLE_VALUE) CancelIoEx(dir_handle_, nullptr);
    session_->shutdown();
    for (auto* t : {&watcher_, &uploader_, &poller_}) if (t->joinable()) t->join();
    CF_CONNECTION_KEY key{}; key.Internal = conn_key_;
    CfDisconnectSyncRoot(key);
    if (dir_handle_ != INVALID_HANDLE_VALUE) CloseHandle(dir_handle_);
    CloseHandle(stop_ev_);
    // The sync root stays registered on purpose: unregistering turns placeholders into plain files and a later
    // mount would then try to upload them. Hydrated files stay readable; cloud-only ones report "provider not running".
    logf("unmounted (sync root left registered)");
}

std::string Provider::status_json() {
    char b[512]; size_t nd, np;
    { std::lock_guard<std::mutex> l(mu_); nd = dirs_.size(); np = pending_.size(); }
    snprintf(b, sizeof b, "{\"pid\":%lu,\"online\":%s,\"populated_dirs\":%zu,\"pending_uploads\":%zu,\"listed\":%llu,\"hydrated\":%llu,\"uploaded\":%llu,\"conflicts\":%llu,\"last_error\":\"%s\"}",
             GetCurrentProcessId(), session_->online() ? "true" : "false", nd, np, (unsigned long long)n_listed_.load(), (unsigned long long)n_hydrated_.load(),
             (unsigned long long)n_uploaded_.load(), (unsigned long long)n_conflicts_.load(), last_error_.c_str());
    return b;
}

// ---- local -> remote -----------------------------------------------------------------------------
void Provider::watcher_loop() {
    std::vector<char> buf(256 * 1024);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (running_) {
        OVERLAPPED ov{}; ov.hEvent = ev; ResetEvent(ev);
        DWORD got = 0;
        if (!ReadDirectoryChangesW(dir_handle_, buf.data(), DWORD(buf.size()), TRUE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_ATTRIBUTES,
                nullptr, &ov, nullptr)) break;
        HANDLE w[2] = {ev, stop_ev_};
        if (WaitForMultipleObjects(2, w, FALSE, INFINITE) != WAIT_OBJECT_0) { CancelIoEx(dir_handle_, &ov); GetOverlappedResult(dir_handle_, &ov, &got, TRUE); break; }
        if (!GetOverlappedResult(dir_handle_, &ov, &got, FALSE)) continue;
        if (got == 0) { logf("watcher overflow: rescanning"); queue_local(L"", 1000); continue; }
        for (char* p = buf.data();;) {
            auto* n = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(p);
            std::wstring rel(n->FileName, n->FileNameLength / sizeof(wchar_t));
            if (n->Action != FILE_ACTION_REMOVED && n->Action != FILE_ACTION_RENAMED_OLD_NAME && !suppressed(rel)) queue_local(rel, cfg_.upload_debounce_ms);
            if (!n->NextEntryOffset) break;
            p += n->NextEntryOffset;
        }
    }
    CloseHandle(ev);
}

static void scan_tree(const fs::path& root, const std::wstring& rel, int depth, size_t& budget, std::vector<std::wstring>& out, std::vector<std::wstring>* populated = nullptr) {
    if (depth > 40 || budget == 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((root / rel / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue;
        if (budget == 0) break; --budget;
        std::wstring r = rel.empty() ? n : rel + L"\\" + n;
        DWORD st = CfGetPlaceholderStateFromFindData(&fd);
        bool placeholder = st != CF_PLACEHOLDER_STATE_INVALID && (st & CF_PLACEHOLDER_STATE_PLACEHOLDER);
        bool dir = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        bool unpopulated = fd.dwFileAttributes & (FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS);
        if (!placeholder || (!dir && !(st & CF_PLACEHOLDER_STATE_IN_SYNC) && !(st & CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK))) out.push_back(r);
        if (dir && !unpopulated) { if (populated && placeholder) populated->push_back(r); scan_tree(root, r, depth + 1, budget, out, populated); }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void Provider::uploader_loop() {
    {   // pick up edits made while the provider was not running
        std::vector<std::wstring> found, populated; size_t budget = 200000;
        scan_tree(cfg_.root, L"", 0, budget, found, &populated);
        {   // folders the platform already populated in an earlier session never call us again: watch them too
            std::lock_guard<std::mutex> l(mu_);
            for (auto& d : populated) { DirState& st = dirs_[d]; st.last_activity = Clock::now() - std::chrono::minutes(10); }
            DirState& root_state = dirs_[L""]; root_state.last_activity = Clock::now() - std::chrono::minutes(10);
        }
        for (auto& r : found) queue_local(r, 500);
        if (!found.empty()) logf("startup scan: %zu local item(s) to sync", found.size());
    }
    while (running_) {
        if (WaitForSingleObject(stop_ev_, 500) == WAIT_OBJECT_0) break;
        std::vector<std::wstring> due;
        {
            std::lock_guard<std::mutex> l(mu_); auto now = Clock::now();
            for (auto& [rel, t] : pending_) if (t <= now) due.push_back(rel);
            for (auto& r : due) pending_.erase(r);
        }
        std::sort(due.begin(), due.end(), [](const std::wstring& a, const std::wstring& b) { return std::count(a.begin(), a.end(), L'\\') < std::count(b.begin(), b.end(), L'\\'); });
        for (auto& rel : due) {
            if (!running_) break;
            int retry = 0;
            if (rel.empty()) { std::vector<std::wstring> found; size_t budget = 200000; scan_tree(cfg_.root, L"", 0, budget, found); for (auto& r : found) queue_local(r, 500); continue; }
            process_local_change(rel, retry);
            if (retry) {
                int n; { std::lock_guard<std::mutex> l(mu_); n = ++retries_[rel]; }
                if (n <= 60) queue_local(rel, retry == 2 ? 10000 : 2500);
                else { logf("giving up uploading %ls after %d attempts", rel.c_str(), n); std::lock_guard<std::mutex> l(mu_); retries_.erase(rel); }
            } else { std::lock_guard<std::mutex> l(mu_); retries_.erase(rel); }
        }
    }
}

namespace {
constexpr int LOCAL_BUSY = 1000, LOCAL_CHANGED = 1001;
bool mark_synced(const fs::path& p, bool is_placeholder, const Identity& id) {
    // A plain handle (not an oplock-protected one): an indexer or antivirus opening the file right after an
    // edit breaks the oplock and invalidates that handle (E_HANDLE).
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) { logf("open for in-sync failed (%lu) %ls", GetLastError(), p.c_str()); return false; }
    HRESULT hr;
    if (is_placeholder) hr = CfUpdatePlaceholder(h, nullptr, &id, sizeof id, nullptr, 0, CF_UPDATE_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    else hr = CfConvertToPlaceholder(h, &id, sizeof id, CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    CloseHandle(h);
    if (FAILED(hr)) { logf("mark in-sync failed 0x%08lX %ls", (unsigned long)hr, p.c_str()); return false; }
    return true;
}
}

int Provider::upload_file(Client& c, const std::wstring& rel, const std::string& rparent, const std::string& rname, bool have_base, uint64_t bsize, uint32_t bmtime,
                          uint64_t& osize, uint32_t& omtime, bool& conflicted, std::string& final_name) {
    HANDLE f = CreateFileW(local_path(rel).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return LOCAL_BUSY;
    struct Closer { HANDLE h; ~Closer() { CloseHandle(h); } } closer{f};
    LARGE_INTEGER sz{}; FILETIME mt{}; GetFileSizeEx(f, &sz); GetFileTime(f, nullptr, nullptr, &mt);
    uint32_t lmtime = ft_to_unix(mt);
    std::string target = join(rparent, rname);
    Attrs ra; int er = c.lstat(target, ra);
    if (er && er != NO_SUCH_FILE) return er;
    uint32_t perm = 0644;
    bool exists = er == OK;
    if (exists) { if (!ra.is_reg()) { conflicted = true; } else perm = ra.perm & 07777; }   // never write through a symlink or over a directory
    std::string tmp = join(rparent, ".wsmfs-" + random_hex() + ".tmp");
    std::string h;
    Attrs create; create.flags = ATTR_PERMISSIONS; create.perm = 0600;
    if (int r = c.open(tmp, OPEN_WRITE | OPEN_CREAT | OPEN_EXCL, create, h)) return r;
    int rc = OK; uint64_t off = 0;
    std::vector<char> buf(1u << 20);
    while (off < uint64_t(sz.QuadPart)) {
        DWORD n = 0;
        if (!ReadFile(f, buf.data(), DWORD(std::min<uint64_t>(buf.size(), uint64_t(sz.QuadPart) - off)), &n, nullptr) || n == 0) { rc = LOCAL_BUSY; break; }
        if ((rc = c.write_all(h, off, buf.data(), n))) break;
        off += n;
    }
    c.close(h);
    LARGE_INTEGER sz2{}; FILETIME mt2{}; GetFileSizeEx(f, &sz2); GetFileTime(f, nullptr, nullptr, &mt2);
    if (rc == OK && (sz2.QuadPart != sz.QuadPart || ft_to_unix(mt2) != lmtime)) rc = LOCAL_CHANGED;   // edited while uploading
    if (rc) { c.remove(tmp); return rc; }
    Attrs sa; sa.flags = ATTR_PERMISSIONS | ATTR_ACMODTIME; sa.perm = perm; sa.atime = sa.mtime = lmtime;
    c.setstat(tmp, sa);
    // Decide: replace only if the remote is still exactly what we last saw; otherwise keep both.
    Attrs ra2; int er2 = c.lstat(target, ra2);
    bool replace_ok = !conflicted && (er2 == NO_SUCH_FILE || (er2 == OK && have_base && ra2.is_reg() && ra2.size == bsize && ra2.mtime == bmtime));
    final_name = rname;
    if (replace_ok) {
        rc = c.rename(tmp, target, true);
        if (rc == FAILURE && er2 == OK && !c.has_extension("posix-rename@openssh.com")) { c.remove(target); rc = c.rename(tmp, target, false); }
    } else {
        conflicted = true; final_name = conflict_name(rname);
        rc = c.rename(tmp, join(rparent, final_name), false);
    }
    if (rc) { c.remove(tmp); return rc; }
    Attrs fa; if (c.lstat(join(rparent, final_name), fa) == OK) { osize = fa.size; omtime = fa.mtime; } else { osize = uint64_t(sz.QuadPart); omtime = lmtime; }
    return OK;
}

void Provider::process_local_change(const std::wstring& rel, int& retry) {
    fs::path P = local_path(rel);
    WIN32_FIND_DATAW fd; HANDLE fh = FindFirstFileW(P.c_str(), &fd);
    if (fh == INVALID_HANDLE_VALUE) return;           // gone: deletes/renames are handled by the notify callbacks
    FindClose(fh);
    std::wstring name = last_component(rel);
    if (is_ignored_local_name(name)) return;
    std::string rname = remote_component(name);
    if (rname.empty()) { logf("not uploading %ls: name cannot be represented on the Mac", rel.c_str()); return; }
    DWORD st = CfGetPlaceholderStateFromFindData(&fd);
    bool placeholder = st != CF_PLACEHOLDER_STATE_INVALID && (st & CF_PLACEHOLDER_STATE_PLACEHOLDER);
    bool insync = placeholder && (st & CF_PLACEHOLDER_STATE_IN_SYNC);
    bool dir = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    if (placeholder && (dir || insync || (st & CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK))) return;   // nothing local to push
    // A cloud-only (dehydrated) file has nothing local to push, and reading it would only hydrate it.
    if (fd.dwFileAttributes & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_OFFLINE)) return;
    logf("local change %ls: placeholder=%d state=0x%lX attrs=0x%lX size=%llu", rel.c_str(), placeholder, (unsigned long)st, (unsigned long)fd.dwFileAttributes, ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && !placeholder) { logf("not uploading %ls: reparse point", rel.c_str()); return; }

    struct Busy { Provider* p; std::wstring r; Busy(Provider* pp, const std::wstring& rr) : p(pp), r(lower(rr)) { std::lock_guard<std::mutex> l(p->mu_); p->busy_.insert(r); } ~Busy() { std::lock_guard<std::mutex> l(p->mu_); p->busy_.erase(r); } } busy(this, rel);
    Identity base{}; bool have_base = false;
    if (placeholder) {
        HANDLE h = nullptr;
        if (FAILED(CfOpenFileWithOplock(P.c_str(), CF_OPEN_FILE_FLAG_NONE, &h))) { retry = 1; return; }
        alignas(8) BYTE buf[sizeof(CF_PLACEHOLDER_BASIC_INFO) + 4096]; DWORD ret = 0;
        if (SUCCEEDED(CfGetPlaceholderInfo(h, CF_PLACEHOLDER_INFO_BASIC, buf, sizeof buf, &ret))) {
            auto* bi = reinterpret_cast<CF_PLACEHOLDER_BASIC_INFO*>(buf);
            have_base = parse_identity(bi->FileIdentity, bi->FileIdentityLength, base);
        }
        CfCloseHandle(h);
    }
    {   // an earlier attempt already uploaded this version but could not mark it in sync: that is our base
        std::lock_guard<std::mutex> l(mu_);
        auto it = last_upload_.find(lower(rel));
        if (it != last_upload_.end()) { base.size = it->second.first; base.mtime = it->second.second; have_base = true; }
    }
    if (placeholder && have_base && !dir) {
        // Not in sync only because it was renamed/touched: if size and mtime still equal what the Mac has, do not re-upload.
        uint64_t lsize = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        if (lsize == base.size && ft_to_unix(fd.ftLastWriteTime) == base.mtime) {
            if (mark_synced(P, true, base)) { logf("%ls unchanged (size and mtime match): marked in sync without upload", rel.c_str()); return; }
            retry = 1; return;
        }
    }
    std::wstring prel = parent_rel(rel);
    uint64_t osize = 0; uint32_t omtime = 0; bool conflicted = false; std::string final_name = rname;
    int rc = session_->run([&](Client& c) -> int {
        std::string rparent; Attrs pa;
        if (int r = resolve_remote(c, prel, false, false, rparent, &pa)) return r == NO_SUCH_FILE ? int(LOCAL_BUSY) : r;
        if (!pa.is_dir()) return int(NO_SUCH_FILE);
        if (dir) {
            std::string target = join(rparent, rname); Attrs ra; int er = c.lstat(target, ra);
            if (er == NO_SUCH_FILE) { if (int r = c.mkdir(target, 0755)) return r; if (c.lstat(target, ra)) { ra = Attrs{}; ra.flags = ATTR_PERMISSIONS | ATTR_ACMODTIME; ra.perm = S_DIR | 0755; ra.mtime = uint32_t(time(nullptr)); } }
            else if (er) return er;
            else if (!ra.is_dir()) { conflicted = true; return OK; }
            osize = 0; omtime = ra.mtime; return OK;
        }
        return upload_file(c, rel, rparent, rname, have_base, base.size, base.mtime, osize, omtime, conflicted, final_name);
    }, true);
    if (rc == LOCAL_BUSY || rc == LOCAL_CHANGED) { retry = 1; return; }
    if (is_connection_error(rc)) { retry = 2; return; }
    if (rc) { logf("upload %ls failed: %s", rel.c_str(), code_name(rc)); last_error_ = code_name(rc); return; }
    if (dir && conflicted) { logf("not creating folder %ls: a file with that name exists on the Mac", rel.c_str()); return; }
    Attrs fa; fa.flags = ATTR_SIZE | ATTR_PERMISSIONS; fa.size = osize; fa.perm = dir ? S_DIR : S_REG; fa.mtime = omtime;
    Identity nid = make_identity(fa, false);
    fs::path final_path = P;
    if (conflicted) {
        // Local edit lost the race with a newer Mac file: the local file now represents the conflict copy.
        std::wstring w; utf8_to_utf16(final_name, w);
        std::wstring new_rel = (prel.empty() ? L"" : prel + L"\\") + escape_component(to_nfc(w));
        final_path = local_path(new_rel);
        suppress(rel); suppress(new_rel);
        if (!MoveFileExW(P.c_str(), final_path.c_str(), 0)) { logf("conflict: could not rename local file %ls", rel.c_str()); return; }
        ++n_conflicts_;
        logf("CONFLICT %ls: the Mac copy changed too. Your version was saved on the Mac as '%s'; the Mac's version will reappear under the original name.", rel.c_str(), final_name.c_str());
        { std::lock_guard<std::mutex> l(mu_); auto it = dirs_.find(prel); if (it != dirs_.end()) it->second.last_relist = Clock::time_point{}; }
    }
    {
        std::lock_guard<std::mutex> l(mu_);
        if (conflicted) last_upload_.erase(lower(rel)); else last_upload_[lower(rel)] = {osize, omtime};
    }
    if (!mark_synced(final_path, placeholder, nid)) { retry = 1; return; }
    { std::lock_guard<std::mutex> l(mu_); last_upload_.erase(lower(rel)); }
    ++n_uploaded_;
    touch_dir(prel);
    logf("uploaded %ls (%llu bytes)", conflicted ? final_path.wstring().c_str() : rel.c_str(), (unsigned long long)osize);
}

// Delete a folder the Mac no longer has, but only if everything inside is an in-sync placeholder (nothing local to lose).
static bool remove_synced_tree(const fs::path& dir, int depth = 0) {
    if (depth > 40) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return RemoveDirectoryW(dir.c_str()) != 0;
    std::vector<std::pair<fs::path, bool>> kids; bool ok = true;
    do {
        std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue;
        DWORD st = CfGetPlaceholderStateFromFindData(&fd);
        if (st == CF_PLACEHOLDER_STATE_INVALID || !(st & CF_PLACEHOLDER_STATE_PLACEHOLDER) || !(st & CF_PLACEHOLDER_STATE_IN_SYNC)) { ok = false; break; }
        kids.push_back({dir / n, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!ok) return false;
    for (auto& [p, is_dir] : kids) if (is_dir ? !remove_synced_tree(p, depth + 1) : !DeleteFileW(p.c_str())) return false;
    return RemoveDirectoryW(dir.c_str()) != 0;
}

// ---- remote -> local -----------------------------------------------------------------------------
bool Provider::refresh_dir(Client& c, const std::wstring& rel) {
    std::string rd; Attrs da;
    if (int r = resolve_remote(c, rel, false, false, rd, &da)) {
        if (r == NO_SUCH_FILE) { std::lock_guard<std::mutex> l(mu_); dirs_.erase(rel); }   // folder vanished; the parent refresh removes it
        return false;
    }
    std::vector<Entry> ents;
    size_t local_dir_len = cfg_.root.wstring().size() + (rel.empty() ? 0 : rel.size() + 1);
    if (list_mapped(c, rd, local_dir_len, ents)) return false;
    fs::path dir = local_path(rel);
    struct Loc { WIN32_FIND_DATAW fd; };
    std::map<std::wstring, Loc> local;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        do { std::wstring n = fd.cFileName; if (n != L"." && n != L"..") local[lower(n)] = Loc{fd}; } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::set<std::wstring> remote_keys;
    std::vector<Entry> create;
    for (auto& e : ents) {
        std::wstring key = lower(e.local); remote_keys.insert(key);
        auto it = local.find(key);
        if (it == local.end()) { create.push_back(e); continue; }
        DWORD st = CfGetPlaceholderStateFromFindData(&it->second.fd);
        bool placeholder = st != CF_PLACEHOLDER_STATE_INVALID && (st & CF_PLACEHOLDER_STATE_PLACEHOLDER);
        if (!placeholder || !(st & CF_PLACEHOLDER_STATE_IN_SYNC) || e.a.is_dir()) continue;    // local-only or locally edited: never touch
        // Compare what we last saw with the Mac now.
        fs::path P = dir / it->second.fd.cFileName;
        {   // an upload/conversion of this very file is in flight: its identity is about to change
            std::wstring k = lower((rel.empty() ? L"" : rel + L"\\") + it->second.fd.cFileName);
            std::lock_guard<std::mutex> l(mu_);
            if (busy_.count(k) || pending_.count((rel.empty() ? L"" : rel + L"\\") + it->second.fd.cFileName) || last_upload_.count(k)) continue;
        }
        HANDLE ph = CreateFileW(P.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (ph == INVALID_HANDLE_VALUE) continue;   // in use: try next round
        alignas(8) BYTE buf[sizeof(CF_PLACEHOLDER_BASIC_INFO) + 4096]; DWORD ret = 0; Identity old{};
        bool ok = SUCCEEDED(CfGetPlaceholderInfo(ph, CF_PLACEHOLDER_INFO_BASIC, buf, sizeof buf, &ret)) &&
                  parse_identity(reinterpret_cast<CF_PLACEHOLDER_BASIC_INFO*>(buf)->FileIdentity, reinterpret_cast<CF_PLACEHOLDER_BASIC_INFO*>(buf)->FileIdentityLength, old);
        Identity now = make_identity(e.a, e.symlink);
        if (ok && (old.size != now.size || old.mtime != now.mtime)) {
            CF_FS_METADATA md{}; LARGE_INTEGER t = unix_to_li(e.a.mtime);
            md.BasicInfo.LastWriteTime = t; md.BasicInfo.CreationTime = t; md.BasicInfo.FileAttributes = e.symlink ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
            md.FileSize.QuadPart = int64_t(e.a.size);
            suppress((rel.empty() ? L"" : rel + L"\\") + it->second.fd.cFileName);
            HRESULT hr = CfUpdatePlaceholder(ph, &md, &now, sizeof now, nullptr, 0, CF_UPDATE_FLAG_MARK_IN_SYNC | CF_UPDATE_FLAG_DEHYDRATE, nullptr, nullptr);
            logf("remote change %ls\\%ls -> update placeholder hr=0x%08lX", rel.c_str(), it->second.fd.cFileName, (unsigned long)hr);
        }
        CloseHandle(ph);
    }
    if (!create.empty()) {
        std::vector<Identity> ids(create.size()); std::vector<CF_PLACEHOLDER_CREATE_INFO> ph(create.size());
        for (size_t i = 0; i < create.size(); ++i) fill_placeholder(create[i], ids[i], ph[i]);
        for (auto& e : create) suppress((rel.empty() ? L"" : rel + L"\\") + e.local);
        DWORD done = 0;
        HRESULT hr = CfCreatePlaceholders(dir.c_str(), ph.data(), DWORD(ph.size()), CF_CREATE_FLAG_NONE, &done);
        logf("remote added %zu entr%s in %ls (hr=0x%08lX, created %lu)", create.size(), create.size() == 1 ? "y" : "ies", rel.empty() ? L"\\" : rel.c_str(), (unsigned long)hr, (unsigned long)done);
    }
    for (auto& [key, l] : local) {
        if (remote_keys.count(key)) continue;
        std::wstring n = l.fd.cFileName;
        if (is_ignored_local_name(n)) continue;
        DWORD st = CfGetPlaceholderStateFromFindData(&l.fd);
        bool placeholder = st != CF_PLACEHOLDER_STATE_INVALID && (st & CF_PLACEHOLDER_STATE_PLACEHOLDER);
        if (!placeholder || !(st & CF_PLACEHOLDER_STATE_IN_SYNC)) continue;   // unsynced local work stays and gets uploaded
        // A skipped remote name (hidden/invalid/too long) is not a deletion.
        std::wstring srel = (rel.empty() ? L"" : rel + L"\\") + n; suppress(srel);
        fs::path P = dir / n;
        bool is_dir = l.fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        BOOL ok = is_dir ? (RemoveDirectoryW(P.c_str()) || remove_synced_tree(P)) : DeleteFileW(P.c_str());
        logf("remote removed %ls -> local delete %s", srel.c_str(), ok ? "ok" : "skipped (in use or not empty)");
        if (ok && is_dir) { std::lock_guard<std::mutex> l2(mu_); dirs_.erase(srel); }
    }
    std::lock_guard<std::mutex> l(mu_);
    DirState& d = dirs_[rel]; d.known = true; d.mtime = da.mtime; d.size = da.size; d.last_relist = Clock::now();
    return true;
}

void Provider::poller_loop() {
    // Every tick: one cheap lstat per populated folder (a changed folder mtime/size => re-list). Folders are visited
    // least-recently-checked first under a time budget, so one slow folder cannot starve the others. Content edits do
    // not change a folder's mtime, so hot folders are also re-listed every relist_s and cold ones every 5 min.
    // A folder whose change was just seen is re-listed once more on the next tick (mtime has 1 s resolution, so a
    // second file created in the same second would otherwise be missed).
    while (running_) {
        if (WaitForSingleObject(stop_ev_, DWORD(cfg_.poll_ms)) == WAIT_OBJECT_0) break;
        std::vector<std::pair<std::wstring, DirState>> work;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (auto& [rel, d] : dirs_) work.push_back({rel, d});
        }
        if (work.empty()) continue;                 // nothing visited yet: leave the guest alone
        std::sort(work.begin(), work.end(), [](auto& x, auto& y) { return x.second.last_check < y.second.last_check; });
        if (work.size() > 64) work.resize(64);
        auto start = Clock::now();
        for (auto& [rel, d] : work) {
            if (!running_ || Clock::now() - start > std::chrono::seconds(3)) break;
            auto now = Clock::now();
            bool hot = now - d.last_activity < std::chrono::minutes(2);
            bool due_relist = d.recheck || d.last_relist == Clock::time_point{} ||
                              now - d.last_relist >= std::chrono::seconds(hot ? cfg_.relist_s : 300);
            bool changed = false;
            int rc = session_->run([&](Client& c) -> int {
                std::string rd; Attrs a;
                if (int r = resolve_remote(c, rel, false, false, rd, &a)) return r;
                changed = a.mtime != d.mtime || a.size != d.size;
                if (changed || due_relist) refresh_dir(c, rel);
                return OK;
            });
            {
                std::lock_guard<std::mutex> l(mu_);
                auto it = dirs_.find(rel);
                if (it != dirs_.end()) { it->second.last_check = Clock::now(); it->second.recheck = changed; }
            }
            if (is_connection_error(rc)) break;     // guest down: stop probing this round; back-off lives in Session
        }
    }
}

}  // namespace wsmfs
