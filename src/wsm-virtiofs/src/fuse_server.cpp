#include "wsm/fuse_server.hpp"
#include "wsm/fuse_abi.hpp"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <condition_variable>
#include <fstream>
#include <sstream>
#include <shlobj.h>
#include <thread>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace wsm::virtiofs {
using namespace fuse;

namespace {
int errno_from_win(DWORD e) {
    switch (e) {
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_NAME: return E_NOENT;
        case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return E_ACCES;
        case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return E_EXIST;
        case ERROR_DIR_NOT_EMPTY: return E_NOTEMPTY;
        case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return E_NOSPC;
        case ERROR_DIRECTORY: return E_NOTDIR;
        case ERROR_WRITE_PROTECT: return E_ROFS;
        case ERROR_INVALID_PARAMETER: return E_INVAL;
        default: return E_IO;
    }
}
std::wstring utf8_to_w(const char* s, size_t n) {
    if (!n) return {};
    int w = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
    std::wstring out(static_cast<size_t>(w), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), out.data(), w);
    return out;
}
std::string w_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}
uint64_t ft_to_unix_ns(FILETIME f, uint32_t* nsec) {
    uint64_t t = (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    uint64_t secs = t / 10000000ull - 11644473600ull;
    *nsec = static_cast<uint32_t>((t % 10000000ull) * 100);
    return secs;
}
FILETIME unix_to_ft(uint64_t secs, uint32_t nsec) {
    uint64_t t = (secs + 11644473600ull) * 10000000ull + nsec / 100;
    FILETIME f; f.dwLowDateTime = static_cast<DWORD>(t); f.dwHighDateTime = static_cast<DWORD>(t >> 32); return f;
}
// Names Win32 would quietly turn into something else are refused: it strips a trailing dot or space (so renaming onto
// "report " would replace "report"), and CON, NUL, COM1 and friends are devices, with or without an extension.
bool bad_name(const std::wstring& n) {
    if (n.empty() || n == L"." || n == L".." || n.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) return true;
    if (n.back() == L'.' || n.back() == L' ') return true;
    std::wstring stem = n.substr(0, n.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto& c : stem) c = static_cast<wchar_t>(towupper(c));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL") return true;
    return stem.size() == 4 && (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) && stem[3] >= L'1' && stem[3] <= L'9';
}
}  // namespace

struct FuseServer::Impl {
    ServerOptions opt;
    std::mutex mu;
    struct Node { std::wstring rel; uint64_t lookups = 0; };
    std::unordered_map<uint64_t, Node> nodes;
    std::unordered_map<std::wstring, uint64_t> by_path;
    std::unordered_map<std::wstring, uint64_t> by_lower;          // lowercase rel -> node id (the watcher reports names in Windows case)
    std::vector<Invalidation> invq; bool inv_overflow = false;
    uint64_t next_node = 2, next_fh = 1;
    std::unordered_map<uint64_t, HANDLE> files;
    struct DirEnt { std::wstring name; bool dir; bool link = false; };
    std::unordered_map<uint64_t, std::vector<DirEnt>> dirs;
    uint32_t uid = 0, gid = 0;

    // ---- host-side metadata cache: one bulk enumeration per directory answers LOOKUP/GETATTR/READDIR(PLUS) -----------------
    // Kept coherent by a ReadDirectoryChangesW watcher on the root (changes made on Windows) and by explicit invalidation on
    // every mutation made through this server. Without a working watcher entries live only 1 s.
    using Clock = std::chrono::steady_clock;
    struct FInfo { std::wstring name; DWORD attrs = 0; uint64_t size = 0; FILETIME ct{}, at{}, wt{}; bool stale = false; };
    struct DirCache { std::unordered_map<std::wstring, FInfo> ents; Clock::time_point at; };
    std::unordered_map<std::wstring, DirCache> dcache;     // key: lowercase relative directory path
    std::atomic<bool> watcher_ok{false}, stop{false};
    struct Watch { HANDLE h = INVALID_HANDLE_VALUE; std::wstring prefix; std::thread t; std::atomic<bool> stopping{false}, done{false}; };
    static void stop_watch(Watch* w) {                     // CancelIoEx only cancels a pending wait: repeat until the thread has seen `stopping`
        w->stopping = true;
        while (!w->done) { CancelIoEx(w->h, nullptr); Sleep(2); }
        if (w->t.joinable()) w->t.join();
        CloseHandle(w->h);
    }
    std::vector<std::unique_ptr<Watch>> watches;
    // shares mode (root = "*", "*:C,D" or "@<config file>"): the export root is virtual, its children are named shares; rel paths look like Name\\sub\\x
    struct Share { std::wstring name, path; bool ro = false; };
    bool multi = false; std::vector<Share> shares; std::vector<std::wstring> protect_abs;     // protect_abs: lowercase absolute prefixes the Mac may not modify
    bool global_ro = false; std::wstring cfg_path; FILETIME cfg_time{}; Clock::time_point last_all{};
    // ---- open-handle cache: a file opened again soon after release reuses its handle (a first open costs ~9 ms through the AV filter)
    struct HEnt { HANDLE h; int refs; Clock::time_point last; };
    std::unordered_map<std::wstring, HEnt> hcache;         // key: lowercase rel + (write ? L"|w" : L"|r")
    std::unordered_map<uint64_t, std::wstring> fhkey;      // open file handle id -> hcache key
    std::unordered_map<uint64_t, HANDLE> fhh;              // open file handle id -> the Win32 handle it uses
    // Handles still referenced when their path was renamed over / deleted / truncated (hdrop): no longer reachable by
    // path (a new OPEN of that path must open the CURRENT file), closed when the last user releases them.
    std::unordered_map<HANDLE, int> detached;
    Clock::time_point last_trim = Clock::now();
    // Closing a handle that wrote data makes the antivirus scan the file (milliseconds): do it on a helper thread, never in a request.
    std::mutex cmu; std::condition_variable ccv; std::vector<HANDLE> closeq; std::thread closer; bool closer_stop = false;
    void defer_close(HANDLE h) { { std::lock_guard<std::mutex> g(cmu); closeq.push_back(h); } ccv.notify_one(); }
    void closer_loop() {
        std::unique_lock<std::mutex> l(cmu);
        for (;;) {
            ccv.wait_for(l, std::chrono::seconds(1), [&] { return closer_stop || !closeq.empty(); });
            if (!cfg_path.empty() && !closer_stop) { l.unlock(); check_cfg(); l.lock(); }
            if (modes_dirty && !closer_stop) {
                l.unlock();                                    // lock order is mu -> cmu (requests call defer_close): never take mu while holding cmu
                { std::lock_guard<std::mutex> g(mu); modes_save(); modes_dirty = false; }
                l.lock();
            }
            std::vector<HANDLE> batch; batch.swap(closeq);
            l.unlock(); for (HANDLE h : batch) CloseHandle(h); l.lock();
            if (closer_stop && closeq.empty()) break;
        }
    }

    static std::wstring lower(std::wstring s) { if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size())); return s; }
    static std::wstring parent_of(const std::wstring& rel) { auto p = rel.find_last_of(L'\\'); return p == std::wstring::npos ? L"" : rel.substr(0, p); }
    static std::wstring base_of(const std::wstring& rel) { auto p = rel.find_last_of(L'\\'); return p == std::wstring::npos ? rel : rel.substr(p + 1); }
    static void fill(FInfo& f, const WIN32_FIND_DATAW& d) {
        f.name = d.cFileName; f.attrs = d.dwFileAttributes; f.size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        f.ct = d.ftCreationTime; f.at = d.ftLastAccessTime; f.wt = d.ftLastWriteTime; f.stale = false;
    }
    int64_t max_age_ms() const { return watcher_ok ? 30000 : 1000; }

    DirCache* get_dir(const std::wstring& rel) {
        const std::wstring key = lower(rel);
        auto now = Clock::now();
        auto it = dcache.find(key);
        if (it != dcache.end()) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.at).count() < max_age_ms()) return &it->second;
            dcache.erase(it);
        }
        if (multi && rel.empty()) {                        // the virtual root: one folder per share
            DirCache& dc = dcache[key]; dc.at = now; dc.ents.clear();
            FILETIME nowft; GetSystemTimeAsFileTime(&nowft);
            for (auto& sh : shares) { FInfo fi; fi.name = sh.name; fi.attrs = FILE_ATTRIBUTE_DIRECTORY; fi.ct = fi.at = fi.wt = nowft; dc.ents[lower(fi.name)] = fi; }
            return &dc;
        }
        std::wstring sp = full(rel); if (sp.empty() || sp.back() != L'\\') sp += L"\\"; sp += L"*";
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileExW(sp.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (f == INVALID_HANDLE_VALUE) return nullptr;
        if (dcache.size() > 8192) dcache.clear();
        DirCache& dc = dcache[key]; dc.at = now; dc.ents.clear();
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            FInfo fi; fill(fi, fd); dc.ents[lower(fi.name)] = std::move(fi);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
        for (auto& hk : hcache) {                          // files we hold open for writing: the enumeration may show old sizes/times
            if (hk.first.size() < 3 || hk.first.compare(hk.first.size() - 2, 2, L"|w") != 0) continue;
            const std::wstring rl = hk.first.substr(0, hk.first.size() - 2);
            if (parent_of(rl) != key) continue;
            auto e = dc.ents.find(base_of(rl));
            if (e != dc.ents.end()) handle_info(rl, e->second);
        }
        return &dc;
    }
    void inval_dir(const std::wstring& rel) { dcache.erase(lower(rel)); }
    void inval_tree(const std::wstring& rel) {
        const std::wstring k = lower(rel), pre = k + L"\\";
        for (auto it = dcache.begin(); it != dcache.end();) { if (it->first == k || it->first.compare(0, pre.size(), pre) == 0) it = dcache.erase(it); else ++it; }
    }
    void stale_entry(const std::wstring& rel) {
        auto it = dcache.find(lower(parent_of(rel)));
        if (it == dcache.end()) return;
        auto e = it->second.ents.find(lower(base_of(rel)));
        if (e != it->second.ents.end()) e->second.stale = true;
    }
    // Symlinks are small regular files (magic WSMLNK1 + newline, then the target) with the Windows SYSTEM attribute (no reparse points, no admin rights needed).
    static bool is_link(const FInfo& f) {
        return (f.attrs & FILE_ATTRIBUTE_SYSTEM) && !(f.attrs & FILE_ATTRIBUTE_DIRECTORY) && f.size >= 8 && f.size <= 4096 + 8 && lower(f.name) != L"desktop.ini";
    }
    static constexpr char kMagic[8] = {'W', 'S', 'M', 'L', 'N', 'K', '1', 10};
    // NTFS directory entries (FindFirstFile / GetFileAttributesEx) lag behind for files with a still-open handle: ask the handle itself.
    bool handle_info(const std::wstring& rel, FInfo& f) {
        auto it = hcache.find(lower(rel) + L"|w");
        if (it == hcache.end()) return false;
        BY_HANDLE_FILE_INFORMATION bi;
        if (!GetFileInformationByHandle(it->second.h, &bi)) return false;
        f.attrs = bi.dwFileAttributes; f.size = (static_cast<uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
        f.ct = bi.ftCreationTime; f.at = bi.ftLastAccessTime; f.wt = bi.ftLastWriteTime; f.stale = false;
        return true;
    }
    // ---- file modes (execute bits): Windows has none, so chmod'ed modes live in a side table persisted outside the shared folder ----
    std::unordered_map<std::wstring, uint32_t> modes;      // lowercase rel -> permission bits (files only)
    bool modes_dirty = false; std::wstring modes_path;
    void modes_load() {
        wchar_t base[MAX_PATH] = {};
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base))) return;
        uint64_t hsh = 1469598103934665603ull; for (wchar_t c : lower(opt.root)) { hsh ^= static_cast<uint64_t>(c); hsh *= 1099511628211ull; }
        wchar_t nm[64]; swprintf(nm, 64, L"\\WSM\\wsmfs-modes-%016llx.txt", static_cast<unsigned long long>(hsh));
        modes_path = std::wstring(base) + nm;
        std::wifstream in(modes_path); std::wstring line;
        while (std::getline(in, line)) { auto t = line.find(L'\t'); if (t != std::wstring::npos) modes[line.substr(t + 1)] = static_cast<uint32_t>(wcstoul(line.c_str(), nullptr, 8)); }
    }
    void modes_save() {
        if (modes_path.empty()) return;
        CreateDirectoryW((modes_path.substr(0, modes_path.find_last_of(L'\\'))).c_str(), nullptr);
        std::wofstream out(modes_path, std::ios::trunc);
        for (auto& kv : modes) out << std::oct << kv.second << std::dec << L'\t' << kv.first << L'\n';
    }
    void set_mode(const std::wstring& rel, uint32_t m) { m &= 0777; if (m == 0644) modes.erase(lower(rel)); else modes[lower(rel)] = m; modes_dirty = true; }
    void mode_move(const std::wstring& from, const std::wstring& to) {
        const std::wstring f = lower(from), pre = f + L"\\", t = lower(to);
        std::vector<std::pair<std::wstring, uint32_t>> mv;
        for (auto it = modes.begin(); it != modes.end();) { if (it->first == f || it->first.compare(0, pre.size(), pre) == 0) { mv.push_back({t + it->first.substr(f.size()), it->second}); it = modes.erase(it); } else ++it; }
        modes.erase(t);   // overwritten target loses its mode
        for (auto& m : mv) modes[m.first] = m.second;
        if (!mv.empty()) modes_dirty = true;
    }
    void mode_drop(const std::wstring& rel) { if (modes.erase(lower(rel))) modes_dirty = true; }
    // Rename with POSIX semantics (replaces a target that is open elsewhere; works while handles are open): NTFS, Windows 10 1709+.
    bool posix_rename(const std::wstring& src, const std::wstring& dst, DWORD& werr) {
        HANDLE hh = CreateFileW(full(src).c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hh == INVALID_HANDLE_VALUE) { werr = GetLastError(); return false; }
        const std::wstring to = full(dst);
        std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + to.size() * sizeof(WCHAR) + sizeof(WCHAR), 0);
        auto* ri = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
        ri->Flags = 0x1 | 0x2;   // FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS
        ri->RootDirectory = nullptr; ri->FileNameLength = static_cast<DWORD>(to.size() * sizeof(WCHAR));
        std::memcpy(ri->FileName, to.data(), to.size() * sizeof(WCHAR));
        BOOL ok = SetFileInformationByHandle(hh, static_cast<FILE_INFO_BY_HANDLE_CLASS>(22) /* FileRenameInfoEx */, ri, static_cast<DWORD>(buf.size()));
        DWORD e = ok ? 0 : GetLastError(); CloseHandle(hh);
        if (ok) return true;
        if (!MoveFileExW(full(src).c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) { werr = GetLastError(); return false; }   // not NTFS / old Windows
        (void)e; return true;
    }
    std::unordered_map<std::wstring, Clock::time_point> self_ev;   // lowercase rel -> until: our own changes, whose watcher echo is ignored
    void note_self(const std::wstring& rel) {
        const auto until = Clock::now() + std::chrono::milliseconds(3000);
        self_ev[lower(rel)] = until; self_ev[lower(parent_of(rel))] = until;      // the parent directory's own mtime event is ours too
        if (self_ev.size() > 4096) self_ev.clear();
    }
    bool is_self(const std::wstring& rel) {
        auto it = self_ev.find(lower(rel));
        if (it == self_ev.end()) return false;
        if (Clock::now() > it->second) { self_ev.erase(it); return false; }
        return true;
    }
    void bump_entry(const std::wstring& rel, uint64_t end) {   // after a write we made: grow size, new mtime, no file API call
        auto it = dcache.find(lower(parent_of(rel)));
        if (it == dcache.end()) return;
        auto e = it->second.ents.find(lower(base_of(rel)));
        if (e == it->second.ents.end()) return;
        if (end > e->second.size) e->second.size = end;
        GetSystemTimeAsFileTime(&e->second.wt);
    }
    void del_entry(const std::wstring& rel) { auto di = dcache.find(lower(parent_of(rel))); if (di != dcache.end()) di->second.ents.erase(lower(base_of(rel))); }
    void put_entry(const std::wstring& rel) {          // refresh or add one entry in its parent's cached listing (one file API call)
        auto di = dcache.find(lower(parent_of(rel)));
        if (di == dcache.end()) return;
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(full(rel).c_str(), GetFileExInfoStandard, &d)) { di->second.ents.erase(lower(base_of(rel))); return; }
        FInfo f; f.name = base_of(rel); f.attrs = d.dwFileAttributes; f.size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        f.ct = d.ftCreationTime; f.at = d.ftLastAccessTime; f.wt = d.ftLastWriteTime; f.stale = false;
        di->second.ents[lower(f.name)] = f;
    }
    // Attributes of one path: from the directory cache when possible (no file API call at all), else from the file system.
    bool info_of(const std::wstring& rel, FInfo& out, int& err) {
        if (multi && rel.empty()) { out = FInfo(); out.attrs = FILE_ATTRIBUTE_DIRECTORY; GetSystemTimeAsFileTime(&out.wt); out.ct = out.at = out.wt; return true; }
        if (!rel.empty()) {
            if (DirCache* dc = get_dir(parent_of(rel))) {
                auto it = dc->ents.find(lower(base_of(rel)));
                if (it == dc->ents.end()) { err = E_NOENT; return false; }         // the enumeration is complete: a miss is a real ENOENT
                if (!it->second.stale) { out = it->second; return true; }
            }
        }
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(full(rel).c_str(), GetFileExInfoStandard, &d)) { err = errno_from_win(GetLastError()); inval_dir(parent_of(rel)); return false; }
        out.name = base_of(rel); out.attrs = d.dwFileAttributes; out.size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        out.ct = d.ftCreationTime; out.at = d.ftLastAccessTime; out.wt = d.ftLastWriteTime; out.stale = false;
        handle_info(rel, out);
        if (!rel.empty()) {
            auto di = dcache.find(lower(parent_of(rel)));
            if (di != dcache.end()) di->second.ents[lower(out.name)] = out;
        }
        return true;
    }

    // ---- handle cache ----
    HANDLE hopen(const std::wstring& rel, bool write, uint64_t fh, DWORD disposition, DWORD& werr) {
        const std::wstring key = lower(rel) + (write ? L"|w" : L"|r");
        auto it = hcache.find(key);
        if (it != hcache.end() && disposition == OPEN_EXISTING) { it->second.refs++; fhkey[fh] = key; fhh[fh] = it->second.h; return it->second.h; }
        HANDLE h = CreateFileW(full(rel).c_str(), write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               disposition, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { werr = GetLastError(); return h; }
        { auto old = hcache.find(key); if (old != hcache.end()) { if (old->second.refs > 0) detached[old->second.h] += old->second.refs; else defer_close(old->second.h); hcache.erase(old); } }
        hcache[key] = HEnt{h, 1, Clock::now()}; fhkey[fh] = key; fhh[fh] = h;
        return h;
    }
    void hrelease(uint64_t fh) {
        auto k = fhkey.find(fh); if (k == fhkey.end()) return;
        auto hh = fhh.find(fh);
        const HANDLE h = hh != fhh.end() ? hh->second : INVALID_HANDLE_VALUE;
        auto e = hcache.find(k->second);
        if (e != hcache.end() && e->second.h == h) {
            if (--e->second.refs <= 0) { e->second.refs = 0; e->second.last = Clock::now(); }
        } else if (auto d = detached.find(h); d != detached.end()) {
            if (--d->second <= 0) { defer_close(h); detached.erase(d); }
        }
        fhkey.erase(k); if (hh != fhh.end()) fhh.erase(hh);
    }
    // Close idle handles of one path (before delete/rename/truncate: a lingering handle would leave a delete pending) or all idle ones older than max_idle_ms.
    void hdrop(const std::wstring& rel) {
        const std::wstring k = lower(rel), pre = k + L"\\";
        for (auto it = hcache.begin(); it != hcache.end();) {
            const std::wstring base = it->first.substr(0, it->first.size() - 2);
            if (base == k || base.compare(0, pre.size(), pre) == 0) {
                if (it->second.refs == 0) defer_close(it->second.h); else detached[it->second.h] += it->second.refs;
                it = hcache.erase(it);
            } else ++it;
        }
    }
    void htrim(int64_t max_idle_ms) {
        auto now = Clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_trim).count() < 250) return;
        last_trim = now;
        for (auto it = hcache.begin(); it != hcache.end();) {
            if (it->second.refs == 0 && (hcache.size() > 256 || std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.last).count() > max_idle_ms)) { defer_close(it->second.h); it = hcache.erase(it); } else ++it;
        }
    }

    uint64_t id_of_lower(const std::wstring& rel) { auto it = by_lower.find(lower(rel)); return it == by_lower.end() ? 0 : it->second; }
    void push_inv(Invalidation&& v) {
        if (invq.size() >= 4096) { inv_overflow = true; return; }
        invq.push_back(std::move(v));
    }
    void push_inode(const std::wstring& rel) { uint64_t id = id_of_lower(rel); if (id) { Invalidation v; v.kind = Invalidation::Inode; v.nodeid = id; push_inv(std::move(v)); } }
    void push_entry(const std::wstring& rel) {          // something appeared, vanished or was renamed at `rel`
        const std::wstring par = parent_of(rel);
        uint64_t pid = par.empty() ? 1 : id_of_lower(par);
        if (pid) { Invalidation v; v.kind = Invalidation::Entry; v.nodeid = pid; v.name = w_to_utf8(base_of(rel)); push_inv(std::move(v));
                   Invalidation w; w.kind = Invalidation::Inode; w.nodeid = pid; push_inv(std::move(w)); }
        push_inode(rel);
    }
    void watch_loop(Watch* w) {
        std::vector<BYTE> buf(256 * 1024);
        while (!stop && !w->stopping) {
            DWORD n = 0;
            BOOL ok = ReadDirectoryChangesW(w->h, buf.data(), static_cast<DWORD>(buf.size()), TRUE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION,
                &n, nullptr, nullptr);
            if (stop || w->stopping) break;
            std::lock_guard<std::mutex> g(mu);
            if (!ok || n == 0) {                            // buffer overflow: anything may have changed (announced at most once a second)
                dcache.clear();
                if (Clock::now() - last_all > std::chrono::seconds(1)) { invq.clear(); Invalidation a; a.kind = Invalidation::All; invq.push_back(a); last_all = Clock::now(); }
                continue;
            }
            for (BYTE* p = buf.data();;) {
                auto* fi = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(p);
                std::wstring rel = w->prefix + std::wstring(fi->FileName, fi->FileNameLength / sizeof(WCHAR));
                if (multi && noisy(rel)) { if (!fi->NextEntryOffset) break; p += fi->NextEntryOffset; continue; }
                if (is_self(rel)) { if (!fi->NextEntryOffset) break; p += fi->NextEntryOffset; continue; }
                if (fi->Action == FILE_ACTION_MODIFIED) { stale_entry(rel); push_inode(rel); }
                else { inval_dir(parent_of(rel)); inval_tree(rel); hdrop(rel); push_entry(rel); }
                if (!fi->NextEntryOffset) break;
                p += fi->NextEntryOffset;
            }
        }
        w->done = true;
    }

    explicit Impl(ServerOptions o) : opt(std::move(o)) {
        while (!opt.root.empty() && (opt.root.back() == L'\\' || opt.root.back() == L'/')) opt.root.pop_back();
        nodes[1] = {L"", 1}; by_path[L""] = 1;
        modes_load();
        closer = std::thread([this] { closer_loop(); });
        if (!opt.root.empty() && (opt.root[0] == L'*' || opt.root[0] == L'@')) {
            multi = true;
            if (opt.root[0] == L'@') cfg_path = opt.root.substr(1);
            load_shares();
            start_watches();
        } else {
            std::vector<std::pair<std::wstring, std::wstring>> roots{{opt.root, L""}};
            start_watches(&roots);
        }
    }
    // ---- shares configuration: text file, one setting per line ("share=Name|C:\\path|rw", "all_drives=1", "protect_system=1", "protect=C:\\x", "read_only=0") ----
    bool load_shares() {                                    // false: the config file can't be read; nothing was changed
        std::vector<Share> sh; std::vector<std::wstring> prot; bool gro = false, prot_sys = true, all_drives = true; std::wstring drive_spec;
        if (opt.root.size() > 2 && opt.root[0] == L'*') drive_spec = opt.root.substr(2);          // "*:C,D"
        if (!cfg_path.empty()) {
            std::ifstream in(cfg_path, std::ios::binary); std::string line; bool any = false;
            // Fail closed: an unreadable file (missing, or locked while the manager rewrites it) used to leave all_drives on and
            // export every fixed drive read-write. Keep what is served (nothing at start-up), leave cfg_time so it is tried again.
            if (!in) return false;
            WIN32_FILE_ATTRIBUTE_DATA d; if (GetFileAttributesExW(cfg_path.c_str(), GetFileExInfoStandard, &d)) cfg_time = d.ftLastWriteTime;
            all_drives = false; any = true;
            while (std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                const auto eq = line.find('='); if (eq == std::string::npos) continue;
                const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
                if (k == "read_only") gro = v == "1";
                else if (k == "protect_system") prot_sys = v != "0";
                else if (k == "all_drives") { all_drives = v != "0" && !v.empty(); if (v.size() > 1 && v != "0") drive_spec = utf8_to_w(v.data(), v.size()); }
                else if (k == "protect") { std::wstring w = lower(utf8_to_w(v.data(), v.size())); while (!w.empty() && w.back() == L'\\') w.pop_back(); if (!w.empty()) prot.push_back(w); }
                else if (k == "share") {
                    const auto a = v.find('|'), b = v.rfind('|'); if (a == std::string::npos || b == a) continue;
                    Share s2; s2.name = utf8_to_w(v.data(), a); s2.path = utf8_to_w(v.data() + a + 1, b - a - 1); s2.ro = v.compare(b + 1, std::string::npos, "ro") == 0;
                    if (s2.name.empty() || s2.name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || s2.path.empty()) continue;
                    sh.push_back(std::move(s2));
                }
            }
            (void)any;
        }
        if (all_drives) {
            const DWORD mask = GetLogicalDrives();
            for (wchar_t c = L'A'; c <= L'Z'; c++) {
                if (!(mask & (1u << (c - L'A')))) continue;
                const std::wstring root = std::wstring(1, c) + L":\\";
                if (drive_spec.empty() ? GetDriveTypeW(root.c_str()) != DRIVE_FIXED : drive_spec.find(c) == std::wstring::npos) continue;
                bool dup = false; for (auto& x : sh) if (lower(x.name) == lower(std::wstring(1, c))) dup = true;
                if (!dup) { Share s2; s2.name = std::wstring(1, c); s2.path = root; sh.push_back(std::move(s2)); }
            }
        }
        if (prot_sys) {
            wchar_t sd[8] = {}; GetEnvironmentVariableW(L"SystemDrive", sd, 8);
            const std::wstring sdl = lower(std::wstring(1, sd[0] ? sd[0] : L'C') + L":");
            for (const wchar_t* p : {L"\\windows", L"\\program files", L"\\program files (x86)", L"\\programdata", L"\\$recycle.bin", L"\\system volume information", L"\\recovery"}) prot.push_back(sdl + p);
        }
        std::vector<Share> uniq; for (auto& x : sh) { bool dup = false; for (auto& y : uniq) if (lower(y.name) == lower(x.name)) dup = true; if (!dup) uniq.push_back(x); }
        shares = std::move(uniq); protect_abs = std::move(prot); global_ro = gro;
        return true;
    }
    void start_watches(const std::vector<std::pair<std::wstring, std::wstring>>* given = nullptr) {
        std::vector<std::pair<std::wstring, std::wstring>> roots;
        if (given) roots = *given; else for (auto& sh : shares) roots.push_back({sh.path, sh.name + L"\\"});
        for (auto& r : roots) {
            HANDLE h = CreateFileW(r.first.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            auto w = std::make_unique<Watch>(); w->h = h; w->prefix = r.second; watcher_ok = true;
            Watch* raw = w.get(); w->t = std::thread([this, raw] { watch_loop(raw); }); watches.push_back(std::move(w));
        }
    }
    // Live reload: the manager rewrites the config file; every setting takes effect within about a second, the guest is told to drop its caches.
    void check_cfg() {                                      // closer thread, no lock held
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (cfg_path.empty() || !GetFileAttributesExW(cfg_path.c_str(), GetFileExInfoStandard, &d)) return;
        if (CompareFileTime(&d.ftLastWriteTime, &cfg_time) == 0) return;
        std::vector<std::unique_ptr<Watch>> old;
        { std::lock_guard<std::mutex> g(mu); if (!load_shares()) return; dcache.clear(); invq.clear(); Invalidation a; a.kind = Invalidation::All; invq.push_back(a); old.swap(watches); }
        for (auto& w : old) stop_watch(w.get());
        std::lock_guard<std::mutex> g(mu); start_watches();
    }
    ~Impl() {
        stop = true;
        for (auto& w : watches) stop_watch(w.get());
        for (auto& h : hcache) defer_close(h.second.h);
        for (auto& d : detached) defer_close(d.first);
        { std::lock_guard<std::mutex> g(cmu); closer_stop = true; } ccv.notify_one(); if (closer.joinable()) closer.join();
        if (modes_dirty) modes_save();
        for (auto& f : files) (void)f;   // handles are owned by hcache
    }

    const Share* find_share(const std::wstring& rel, std::wstring& rest) const {
        const auto p = rel.find(L'\\'); const std::wstring nm = lower(p == std::wstring::npos ? rel : rel.substr(0, p));
        rest = p == std::wstring::npos ? L"" : rel.substr(p + 1);
        for (auto& sh : shares) if (lower(sh.name) == nm) return &sh;
        return nullptr;
    }
    std::wstring full(const std::wstring& rel) const {
        if (!multi) return rel.empty() ? opt.root : opt.root + L"\\" + rel;
        std::wstring rest; const Share* sh = find_share(rel, rest);
        if (!sh) return L"\\\\?\\wsmfs-no-such-share";                 // never exists: lookups fail with ENOENT
        std::wstring base = sh->path; while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
        if (rest.empty()) return base.size() == 2 && base[1] == L':' ? base + L"\\" : base;
        return base + L"\\" + rest;
    }
    bool ro_path(const std::wstring& rel) const {
        if (opt.read_only || global_ro) return true;
        if (!multi) return false;
        std::wstring rest; const Share* sh = find_share(rel, rest);
        if (!sh) return true;
        if (sh->ro) return true;
        const std::wstring a = lower(full(rel));
        return under_protected(a);
    }
    bool under_protected(const std::wstring& a) const {     // a: lowercase absolute path
        for (auto& p : protect_abs) if (a == p || a.compare(0, p.size() + 1, p + L"\\") == 0) return true;
        return false;
    }
    // For anything that changes the disk: also follow junctions and links, so "C:/Users/All Users" counts as ProgramData.
    // What doesn't exist yet is resolved from its deepest existing folder.
    bool write_refused(const std::wstring& rel) const {
        if (ro_path(rel)) return true;
        if (!multi || protect_abs.empty()) return false;
        std::wstring head = full(rel), tail;
        for (;;) {
            HANDLE h = CreateFileW(head.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                wchar_t buf[1024]; const DWORD n = GetFinalPathNameByHandleW(h, buf, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
                CloseHandle(h);
                if (n == 0 || n >= 1024) return false;
                std::wstring real(buf, n);
                if (real.compare(0, 4, L"\\\\?\\") == 0) real.erase(0, 4);
                while (!real.empty() && real.back() == L'\\') real.pop_back();
                return under_protected(lower(real + tail));
            }
            const auto cut = head.find_last_of(L'\\');
            if (cut == std::wstring::npos || cut < 2) return false;
            tail = head.substr(cut) + tail; head.erase(cut);
            if (head.size() == 2 && head[1] == L':') head += L'\\';
            if (head.size() == 3) { return under_protected(lower(head.substr(0, 2) + tail)); }
        }
    }
    bool noisy(const std::wstring& rel) const {            // churn nobody browses: its events would only flood the guest
        const std::wstring l = lower(full(rel));
        for (auto& p : protect_abs) if (l == p || l.compare(0, p.size() + 1, p + L"\\") == 0) return true;
        return l.find(L"\\appdata\\local\\temp\\") != std::wstring::npos || l.find(L"\\appdata\\local\\microsoft\\") != std::wstring::npos ||
               l.find(L"\\appdata\\local\\packages\\") != std::wstring::npos || l.find(L"\\appdata\\local\\google\\") != std::wstring::npos ||
               l.find(L"\\pagefile.sys") != std::wstring::npos || l.find(L"\\hiberfil.sys") != std::wstring::npos || l.find(L"\\swapfile.sys") != std::wstring::npos;
    }
    static std::wstring join(const std::wstring& dir, const std::wstring& name) { return dir.empty() ? name : dir + L"\\" + name; }

    uint64_t node_for(const std::wstring& rel) {
        auto it = by_path.find(rel);
        if (it != by_path.end()) return it->second;
        uint64_t id = next_node++; nodes[id] = {rel, 0}; by_path[rel] = id; by_lower[lower(rel)] = id; return id;
    }

    static std::vector<uint8_t> reply(uint64_t unique, int err, const void* data = nullptr, size_t n = 0) {
        std::vector<uint8_t> r(sizeof(OutHeader) + (err ? 0 : n));
        OutHeader h{static_cast<uint32_t>(r.size()), err ? -err : 0, unique};
        std::memcpy(r.data(), &h, sizeof h);
        if (!err && n) std::memcpy(r.data() + sizeof h, data, n);
        return r;
    }
    template <class T, class = std::enable_if_t<std::is_class_v<T>>> static std::vector<uint8_t> reply(uint64_t u, const T& v) { return reply(u, 0, &v, sizeof v); }

    bool attr_of(const std::wstring& rel, uint64_t nodeid, Attr& a, int& err) {
        FInfo d;
        if (!info_of(rel, d, err)) return false;
        const bool dir = (d.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool ro = (d.attrs & FILE_ATTRIBUTE_READONLY) != 0 || ro_path(rel);
        a = {};
        a.ino = nodeid;
        a.size = dir ? 4096 : d.size;
        a.blocks = (a.size + 511) / 512;
        a.atime = ft_to_unix_ns(d.at, &a.atimensec);
        a.mtime = ft_to_unix_ns(d.wt, &a.mtimensec);
        a.ctime = a.mtime; a.ctimensec = a.mtimensec;   // 'change time': follows the last write so the guest notices edits made on Windows
        a.mode = dir ? (S_IFDIR_ | (ro ? 0555 : 0755)) : (S_IFREG_ | (ro ? 0444 : 0644));
        if (is_link(d)) { a.mode = 0120777; a.size = d.size - 8; a.blocks = 0; }
        else if (!dir) { auto mi = modes.find(lower(rel)); if (mi != modes.end()) a.mode = S_IFREG_ | (mi->second & 0777); }
        a.nlink = dir ? 2 : 1; a.uid = uid; a.gid = gid; a.blksize = 4096;
        return true;
    }
    void split_timeout(uint64_t& secs, uint32_t& nsec) const {
        secs = static_cast<uint64_t>(opt.attr_timeout_s); nsec = static_cast<uint32_t>((opt.attr_timeout_s - secs) * 1e9);
    }
    bool entry_for(const std::wstring& rel, EntryOut& e, int& err) {
        Attr a;
        uint64_t id = node_for(rel);
        if (!attr_of(rel, id, a, err)) return false;
        e = {}; e.nodeid = id; e.attr = a; nodes[id].lookups++;
        split_timeout(e.entry_valid, e.entry_valid_nsec); e.attr_valid = e.entry_valid; e.attr_valid_nsec = e.entry_valid_nsec;
        return true;
    }
    static const char* name_of(const uint8_t* p, size_t n, size_t& len) {
        const char* s = reinterpret_cast<const char*>(p); len = strnlen(s, n); return s;
    }
    // Subtree rename bookkeeping: every known node below `from` moves to `to`.
    void move_paths(const std::wstring& from, const std::wstring& to) {
        std::vector<std::pair<std::wstring, uint64_t>> moved;
        for (auto& kv : by_path) if (kv.first == from || kv.first.compare(0, from.size() + 1, from + L"\\") == 0) moved.push_back(kv);
        for (auto& kv : moved) {
            by_path.erase(kv.first); by_lower.erase(lower(kv.first));
            std::wstring np = to + kv.first.substr(from.size());
            nodes[kv.second].rel = np; by_path[np] = kv.second; by_lower[lower(np)] = kv.second;
        }
    }

    std::vector<uint8_t> handle(const uint8_t* req, size_t len);
};

std::vector<uint8_t> FuseServer::Impl::handle(const uint8_t* req, size_t len) {
    if (len < sizeof(InHeader)) return {};
    InHeader h; std::memcpy(&h, req, sizeof h);
    if (h.len && h.len < sizeof h) return {};                 // the guest's length: under a header it would wrap alen below
    const uint8_t* arg = req + sizeof h;
    const size_t alen = std::min<size_t>(len, h.len ? h.len : len) - sizeof h;
    uid = h.uid; gid = h.gid;
    htrim(2000);
    auto need = [&](size_t n) { return alen >= n; };
    auto node_rel = [&](uint64_t id, std::wstring& rel) { auto it = nodes.find(id); if (it == nodes.end()) return false; rel = it->second.rel; return true; };
    std::wstring rel;
    auto readonly = [&] { return write_refused(rel); };      // read-only share or a protected system path (drives mode)

    switch (h.opcode) {
    case INIT: {
        if (!need(sizeof(InitIn))) return reply(h.unique, E_INVAL);
        InitIn in; std::memcpy(&in, arg, sizeof in);
        InitOut o{}; o.major = 7; o.minor = std::min<uint32_t>(in.minor, 31);
        o.max_readahead = in.max_readahead;
        o.flags = in.flags & (INIT_ASYNC_READ | INIT_BIG_WRITES | INIT_AUTO_INVAL_DATA | INIT_DO_READDIRPLUS | INIT_READDIRPLUS_AUTO);
        o.max_background = 64; o.congestion_threshold = 48; o.max_write = 1 << 20; o.time_gran = 100; o.max_pages = 256;
        return reply(h.unique, 0, &o, o.minor >= 23 ? sizeof o : 24);
    }
    case DESTROY: return reply(h.unique, 0);
    case FORGET: case BATCH_FORGET: {
        auto drop = [&](uint64_t id, uint64_t n) {
            auto it = nodes.find(id); if (it == nodes.end() || id == 1) return;
            it->second.lookups = it->second.lookups > n ? it->second.lookups - n : 0;
            if (!it->second.lookups) { by_path.erase(it->second.rel); by_lower.erase(lower(it->second.rel)); nodes.erase(it); }
        };
        if (h.opcode == FORGET && need(sizeof(ForgetIn))) { ForgetIn f; std::memcpy(&f, arg, sizeof f); drop(h.nodeid, f.nlookup); }
        if (h.opcode == BATCH_FORGET && need(sizeof(BatchForgetIn))) {
            BatchForgetIn b; std::memcpy(&b, arg, sizeof b);
            for (uint32_t i = 0; i < b.count && alen >= sizeof b + (i + 1) * sizeof(ForgetOne); ++i) {
                ForgetOne o; std::memcpy(&o, arg + sizeof b + i * sizeof o, sizeof o); drop(o.nodeid, o.nlookup);
            }
        }
        return {};
    }
    case LOOKUP: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        size_t n; const char* s = name_of(arg, alen, n); std::wstring name = utf8_to_w(s, n);
        if (bad_name(name)) return reply(h.unique, E_NOENT);
        EntryOut e; int err;
        if (!entry_for(join(rel, name), e, err)) return reply(h.unique, err);
        return reply(h.unique, e);
    }
    case GETATTR: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        AttrOut o{}; int err;
        if (!attr_of(rel, h.nodeid, o.attr, err)) return reply(h.unique, err);
        split_timeout(o.attr_valid, o.attr_valid_nsec);
        return reply(h.unique, o);
    }
    case SETATTR: {
        if (!need(sizeof(SetattrIn)) || !node_rel(h.nodeid, rel)) return reply(h.unique, E_INVAL);
        if (readonly()) return reply(h.unique, E_ROFS);
        SetattrIn s; std::memcpy(&s, arg, sizeof s);
        const std::wstring path = full(rel);
        stale_entry(rel);
        note_self(rel);
        if (s.valid & FATTR_MODE) set_mode(rel, s.mode);
        if (s.valid & FATTR_SIZE) {
            hdrop(rel);
            HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
            LARGE_INTEGER li; li.QuadPart = static_cast<LONGLONG>(s.size);
            bool ok = SetFilePointerEx(hf, li, nullptr, FILE_BEGIN) && SetEndOfFile(hf);
            DWORD e = GetLastError(); CloseHandle(hf);
            if (!ok) return reply(h.unique, errno_from_win(e));
        }
        if (s.valid & (FATTR_ATIME | FATTR_MTIME)) {
            HANDLE hf = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                FILETIME now; GetSystemTimeAsFileTime(&now);
                FILETIME at = (s.valid & FATTR_ATIME_NOW) ? now : unix_to_ft(s.atime, s.atimensec);
                FILETIME mt = (s.valid & FATTR_MTIME_NOW) ? now : unix_to_ft(s.mtime, s.mtimensec);
                SetFileTime(hf, nullptr, (s.valid & FATTR_ATIME) ? &at : nullptr, (s.valid & FATTR_MTIME) ? &mt : nullptr);
                CloseHandle(hf);
            }
        }
        AttrOut o{}; int err;
        if (!attr_of(rel, h.nodeid, o.attr, err)) return reply(h.unique, err);
        split_timeout(o.attr_valid, o.attr_valid_nsec);
        return reply(h.unique, o);
    }
    case OPEN: case CREATE: case MKDIR: case UNLINK: case RMDIR: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        if (h.opcode == OPEN) {
            if (!need(sizeof(OpenIn))) return reply(h.unique, E_INVAL);
            OpenIn in; std::memcpy(&in, arg, sizeof in);
            const bool write = (in.flags & 3) != 0;
            if (write && readonly()) return reply(h.unique, E_ROFS);
            uint64_t fh = next_fh++; DWORD werr = 0;
            HANDLE hf = hopen(rel, write, fh, OPEN_EXISTING, werr);
            if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(werr));
            files[fh] = hf;
            OpenOut o{}; o.fh = fh; return reply(h.unique, o);
        }
        if (readonly()) return reply(h.unique, E_ROFS);
        const size_t skip = h.opcode == CREATE ? sizeof(CreateIn) : h.opcode == MKDIR ? sizeof(MkdirIn) : 0;
        if (!need(skip)) return reply(h.unique, E_INVAL);
        size_t n; const char* s = name_of(arg + skip, alen - skip, n); std::wstring name = utf8_to_w(s, n);
        if (bad_name(name)) return reply(h.unique, E_INVAL);
        const std::wstring child = join(rel, name), path = full(child);
        if (write_refused(child)) return reply(h.unique, E_ROFS);
        if (h.opcode == UNLINK || h.opcode == RMDIR) {
            hdrop(child); note_self(child);
            const bool ok = h.opcode == UNLINK ? DeleteFileW(path.c_str()) : RemoveDirectoryW(path.c_str());
            if (ok) { del_entry(child); mode_drop(child); if (h.opcode == RMDIR) inval_tree(child); } else inval_dir(rel);
            if (!ok) return reply(h.unique, errno_from_win(GetLastError()));
            return reply(h.unique, 0);
        }
        EntryOut e; int err;
        if (h.opcode == MKDIR) {
            note_self(child);
            const bool mk = CreateDirectoryW(path.c_str(), nullptr); if (mk) put_entry(child); else inval_dir(rel);
            if (!mk) return reply(h.unique, errno_from_win(GetLastError()));
            if (!entry_for(child, e, err)) return reply(h.unique, err);
            return reply(h.unique, e);
        }
        CreateIn ci; std::memcpy(&ci, arg, sizeof ci);
        if ((ci.mode & 0111) != 0) set_mode(child, ci.mode & ~ci.umask);
        uint64_t fh = next_fh++; DWORD werr = 0;
        hdrop(child); note_self(child);
        HANDLE hf = hopen(child, true, fh, CREATE_NEW, werr);
        if (hf != INVALID_HANDLE_VALUE) put_entry(child); else inval_dir(rel);
        if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(werr));
        files[fh] = hf;
        if (!entry_for(child, e, err)) return reply(h.unique, err);
        std::vector<uint8_t> out(sizeof e + sizeof(OpenOut)); OpenOut oo{}; oo.fh = fh;
        std::memcpy(out.data(), &e, sizeof e); std::memcpy(out.data() + sizeof e, &oo, sizeof oo);
        return reply(h.unique, 0, out.data(), out.size());
    }
    case READ: {
        if (!need(sizeof(ReadIn))) return reply(h.unique, E_INVAL);
        ReadIn in; std::memcpy(&in, arg, sizeof in);
        auto it = files.find(in.fh); if (it == files.end()) return reply(h.unique, E_BADF);
        std::vector<uint8_t> buf(std::min<uint32_t>(in.size, 1u << 20));
        OVERLAPPED ov{}; ov.Offset = static_cast<DWORD>(in.offset); ov.OffsetHigh = static_cast<DWORD>(in.offset >> 32);
        DWORD got = 0;
        if (!ReadFile(it->second, buf.data(), static_cast<DWORD>(buf.size()), &got, &ov)) {
            DWORD e = GetLastError(); if (e != ERROR_HANDLE_EOF) return reply(h.unique, errno_from_win(e)); got = 0;
        }
        return reply(h.unique, 0, buf.data(), got);
    }
    case WRITE: {
        if (!need(sizeof(WriteIn))) return reply(h.unique, E_INVAL);
        WriteIn in; std::memcpy(&in, arg, sizeof in);
        auto it = files.find(in.fh); if (it == files.end()) return reply(h.unique, E_BADF);
        // WRITE carries a file handle, not a path: take the path from the handle (key "<lower rel>|w"). With rel left empty,
        // drives/shares mode found no share for "" and refused every write while SETATTR still truncated the file.
        { auto k = fhkey.find(in.fh); if (k != fhkey.end() && k->second.size() >= 2) rel = k->second.substr(0, k->second.size() - 2); }
        if (readonly()) return reply(h.unique, E_ROFS);
        if (alen < sizeof in + in.size) return reply(h.unique, E_INVAL);
        OVERLAPPED ov{}; ov.Offset = static_cast<DWORD>(in.offset); ov.OffsetHigh = static_cast<DWORD>(in.offset >> 32);
        DWORD put = 0;
        if (!WriteFile(it->second, arg + sizeof in, in.size, &put, &ov)) return reply(h.unique, errno_from_win(GetLastError()));
        { auto k = fhkey.find(in.fh); if (k != fhkey.end()) { auto sep = k->second.size() - 2; const std::wstring wr = k->second.substr(0, sep); bump_entry(wr, in.offset + put); note_self(wr); } }
        WriteOut o{put, 0}; return reply(h.unique, o);
    }
    case RELEASE: case FLUSH: case FSYNC: {
        if (!need(sizeof(uint64_t))) return reply(h.unique, E_INVAL);
        uint64_t fh; std::memcpy(&fh, arg, sizeof fh);
        auto it = files.find(fh);
        if (it != files.end()) {
            if (h.opcode == FSYNC) FlushFileBuffers(it->second);
            if (h.opcode == RELEASE) { hrelease(fh); files.erase(it); }
        }
        return reply(h.unique, 0);
    }
    case OPENDIR: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        inval_dir(rel);                                   // a fresh listing for every opendir (keeps `ls` exact); entries then serve the lookups
        DirCache* dc = get_dir(rel);
        if (!dc) return reply(h.unique, errno_from_win(GetLastError()));
        std::vector<DirEnt> v; v.reserve(dc->ents.size());
        for (auto& kv : dc->ents) v.push_back({kv.second.name, (kv.second.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0, is_link(kv.second)});
        uint64_t fh = next_fh++; dirs[fh] = std::move(v);
        OpenOut o{}; o.fh = fh; return reply(h.unique, o);
    }
    case RELEASEDIR: case FSYNCDIR: {
        if (need(sizeof(uint64_t)) && h.opcode == RELEASEDIR) { uint64_t fh; std::memcpy(&fh, arg, sizeof fh); dirs.erase(fh); }
        return reply(h.unique, 0);
    }
    case READDIR: case READDIRPLUS: {
        if (!need(sizeof(ReadIn)) || !node_rel(h.nodeid, rel)) return reply(h.unique, E_INVAL);
        ReadIn in; std::memcpy(&in, arg, sizeof in);
        auto it = dirs.find(in.fh); if (it == dirs.end()) return reply(h.unique, E_BADF);
        const bool plus = h.opcode == READDIRPLUS;
        std::vector<uint8_t> out;
        // Entry index space: plain READDIR lists "." and ".." first; READDIRPLUS leaves them out (the kernel ignores them).
        std::vector<DirEnt> all;
        if (!plus) { all.push_back({L".", true}); all.push_back({L"..", true}); }
        all.insert(all.end(), it->second.begin(), it->second.end());
        for (size_t i = in.offset; i < all.size(); ++i) {
            const std::string name = w_to_utf8(all[i].name);
            const size_t rec = (sizeof(Dirent) + name.size() + 7) & ~size_t(7);
            const size_t total = rec + (plus ? sizeof(EntryOut) : 0);
            if (out.size() + total > in.size) break;
            const size_t at = out.size(); out.resize(at + total);
            EntryOut e{}; uint64_t ino = 1;
            if (plus) {
                int err;
                if (!entry_for(join(rel, all[i].name), e, err)) { out.resize(at); continue; }   // vanished between listing and now
                std::memcpy(out.data() + at, &e, sizeof e); ino = e.nodeid;
            } else if (all[i].name != L"." && all[i].name != L"..") ino = node_for(join(rel, all[i].name));
            Dirent d{ino, i + 1, static_cast<uint32_t>(name.size()), all[i].dir ? 4u : (all[i].link ? 10u : 8u)};   // DT_DIR / DT_LNK / DT_REG
            std::memcpy(out.data() + at + (plus ? sizeof e : 0), &d, sizeof d);
            std::memcpy(out.data() + at + (plus ? sizeof e : 0) + sizeof d, name.data(), name.size());
        }
        return reply(h.unique, 0, out.data(), out.size());
    }
    case RENAME: case RENAME2: {
        const size_t skip = h.opcode == RENAME ? sizeof(RenameIn) : sizeof(Rename2In);
        if (!need(skip) || !node_rel(h.nodeid, rel)) return reply(h.unique, E_INVAL);
        if (readonly()) return reply(h.unique, E_ROFS);
        uint64_t newdir; std::memcpy(&newdir, arg, sizeof newdir);
        std::wstring newrel; if (!node_rel(newdir, newrel)) return reply(h.unique, E_NOENT);
        if (write_refused(newrel)) return reply(h.unique, E_ROFS);
        size_t n1; const char* a = name_of(arg + skip, alen - skip, n1);
        if (n1 >= alen - skip) return reply(h.unique, E_INVAL);   // no NUL after the first name: the second length would wrap
        size_t n2; const char* b = name_of(arg + skip + n1 + 1, alen - skip - n1 - 1, n2);
        std::wstring from = utf8_to_w(a, n1), to = utf8_to_w(b, n2);
        if (bad_name(from) || bad_name(to)) return reply(h.unique, E_INVAL);
        const std::wstring src = join(rel, from), dst = join(newrel, to);
        if (write_refused(src) || write_refused(dst)) return reply(h.unique, E_ROFS);
        hdrop(src); hdrop(dst); note_self(src); note_self(dst);
        { DWORD werr = 0; if (!posix_rename(src, dst, werr)) { inval_dir(rel); inval_dir(newrel); return reply(h.unique, errno_from_win(werr)); } }
        mode_move(src, dst);
        del_entry(src); inval_tree(src); inval_tree(dst); put_entry(dst);
        move_paths(src, dst);
        return reply(h.unique, 0);
    }
    case STATFS: {
        ULARGE_INTEGER avail, total, freeb;
        Kstatfs k{}; k.bsize = k.frsize = 4096; k.namelen = 255;
        if (GetDiskFreeSpaceExW(multi ? (shares.empty() ? L"C:\\" : shares[0].path.c_str()) : opt.root.c_str(), &avail, &total, &freeb)) { k.blocks = total.QuadPart / 4096; k.bfree = freeb.QuadPart / 4096; k.bavail = avail.QuadPart / 4096; }
        k.files = 1u << 24; k.ffree = 1u << 23;
        return reply(h.unique, k);
    }
    case READLINK: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        HANDLE hf = CreateFileW(full(rel).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
        char buf[4096 + 8 + 1]; DWORD got = 0; const BOOL ok = ReadFile(hf, buf, sizeof(buf) - 1, &got, nullptr); CloseHandle(hf);
        if (!ok || got < 8 || std::memcmp(buf, kMagic, 8) != 0) return reply(h.unique, E_INVAL);   // not one of our symlinks
        return reply(h.unique, 0, buf + 8, got - 8);
    }
    case SYMLINK: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        if (readonly()) return reply(h.unique, E_ROFS);
        size_t n1; const char* a = name_of(arg, alen, n1);
        size_t n2 = 0; const char* b = n1 + 1 < alen ? name_of(arg + n1 + 1, alen - n1 - 1, n2) : nullptr;
        std::wstring name = utf8_to_w(a, n1);
        if (bad_name(name) || !b || n2 == 0 || n2 > 4096) return reply(h.unique, E_INVAL);
        const std::wstring child = join(rel, name);
        if (write_refused(child)) return reply(h.unique, E_ROFS);
        note_self(child);
        HANDLE hf = CreateFileW(full(child).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_SYSTEM, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
        std::string content(kMagic, 8); content.append(b, n2);
        DWORD put = 0; const BOOL ok = WriteFile(hf, content.data(), static_cast<DWORD>(content.size()), &put, nullptr); CloseHandle(hf);
        if (!ok) { DeleteFileW(full(child).c_str()); return reply(h.unique, E_IO); }
        put_entry(child);
        EntryOut e; int err;
        if (!entry_for(child, e, err)) return reply(h.unique, err);
        return reply(h.unique, e);
    }
    case ACCESS: return reply(h.unique, 0);
    case INTERRUPT: return {};
    default: return reply(h.unique, E_NOSYS);   // symlinks, hard links, xattrs, locks, ioctl, ...
    }
}

void FuseServer::drain_invalidations(std::vector<Invalidation>& out, size_t max, bool& overflow) {
    std::lock_guard<std::mutex> g(impl_->mu);
    overflow = impl_->inv_overflow; impl_->inv_overflow = false;
    size_t n = std::min(max, impl_->invq.size());
    out.insert(out.end(), std::make_move_iterator(impl_->invq.begin()), std::make_move_iterator(impl_->invq.begin() + n));
    impl_->invq.erase(impl_->invq.begin(), impl_->invq.begin() + n);
}

FuseServer::FuseServer(ServerOptions o) : impl_(std::make_unique<Impl>(std::move(o))) {}
FuseServer::~FuseServer() = default;
std::vector<uint8_t> FuseServer::handle(const uint8_t* req, size_t len) { std::lock_guard<std::mutex> g(impl_->mu); return impl_->handle(req, len); }

}  // namespace wsm::virtiofs
