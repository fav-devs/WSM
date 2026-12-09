#include "wsm/fuse_server.hpp"
#include "wsm/fuse_abi.hpp"
#include <windows.h>
#include <algorithm>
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
bool bad_name(const std::wstring& n) {
    return n.empty() || n == L"." || n == L".." || n.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos;
}
}  // namespace

struct FuseServer::Impl {
    ServerOptions opt;
    std::mutex mu;
    struct Node { std::wstring rel; uint64_t lookups = 0; };
    std::unordered_map<uint64_t, Node> nodes;
    std::unordered_map<std::wstring, uint64_t> by_path;
    uint64_t next_node = 2, next_fh = 1;
    std::unordered_map<uint64_t, HANDLE> files;
    struct DirEnt { std::wstring name; bool dir; };
    std::unordered_map<uint64_t, std::vector<DirEnt>> dirs;
    uint32_t uid = 0, gid = 0;

    explicit Impl(ServerOptions o) : opt(std::move(o)) {
        while (!opt.root.empty() && (opt.root.back() == L'\\' || opt.root.back() == L'/')) opt.root.pop_back();
        nodes[1] = {L"", 1}; by_path[L""] = 1;
    }
    ~Impl() { for (auto& f : files) CloseHandle(f.second); }

    std::wstring full(const std::wstring& rel) const { return rel.empty() ? opt.root : opt.root + L"\\" + rel; }
    static std::wstring join(const std::wstring& dir, const std::wstring& name) { return dir.empty() ? name : dir + L"\\" + name; }

    uint64_t node_for(const std::wstring& rel) {
        auto it = by_path.find(rel);
        if (it != by_path.end()) return it->second;
        uint64_t id = next_node++; nodes[id] = {rel, 0}; by_path[rel] = id; return id;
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
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(full(rel).c_str(), GetFileExInfoStandard, &d)) { err = errno_from_win(GetLastError()); return false; }
        const bool dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool ro = (d.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0 || opt.read_only;
        a = {};
        a.ino = nodeid;
        a.size = dir ? 4096 : ((static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow);
        a.blocks = (a.size + 511) / 512;
        a.atime = ft_to_unix_ns(d.ftLastAccessTime, &a.atimensec);
        a.mtime = ft_to_unix_ns(d.ftLastWriteTime, &a.mtimensec);
        a.ctime = a.mtime; a.ctimensec = a.mtimensec;   // 'change time': follows the last write so the guest notices edits made on Windows
        a.mode = dir ? (S_IFDIR_ | (ro ? 0555 : 0755)) : (S_IFREG_ | (ro ? 0444 : 0644));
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
            by_path.erase(kv.first);
            std::wstring np = to + kv.first.substr(from.size());
            nodes[kv.second].rel = np; by_path[np] = kv.second;
        }
    }

    std::vector<uint8_t> handle(const uint8_t* req, size_t len);
};

std::vector<uint8_t> FuseServer::Impl::handle(const uint8_t* req, size_t len) {
    if (len < sizeof(InHeader)) return {};
    InHeader h; std::memcpy(&h, req, sizeof h);
    const uint8_t* arg = req + sizeof h;
    const size_t alen = std::min<size_t>(len, h.len ? h.len : len) - sizeof h;
    uid = h.uid; gid = h.gid;
    auto need = [&](size_t n) { return alen >= n; };
    auto node_rel = [&](uint64_t id, std::wstring& rel) { auto it = nodes.find(id); if (it == nodes.end()) return false; rel = it->second.rel; return true; };
    auto readonly = [&] { return opt.read_only; };
    std::wstring rel;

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
            if (!it->second.lookups) { by_path.erase(it->second.rel); nodes.erase(it); }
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
        if (s.valid & FATTR_SIZE) {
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
            HANDLE hf = CreateFileW(full(rel).c_str(), write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
            if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
            uint64_t fh = next_fh++; files[fh] = hf;
            OpenOut o{}; o.fh = fh; return reply(h.unique, o);
        }
        if (readonly()) return reply(h.unique, E_ROFS);
        const size_t skip = h.opcode == CREATE ? sizeof(CreateIn) : h.opcode == MKDIR ? sizeof(MkdirIn) : 0;
        if (!need(skip)) return reply(h.unique, E_INVAL);
        size_t n; const char* s = name_of(arg + skip, alen - skip, n); std::wstring name = utf8_to_w(s, n);
        if (bad_name(name)) return reply(h.unique, E_INVAL);
        const std::wstring child = join(rel, name), path = full(child);
        if (h.opcode == UNLINK || h.opcode == RMDIR) {
            const bool ok = h.opcode == UNLINK ? DeleteFileW(path.c_str()) : RemoveDirectoryW(path.c_str());
            if (!ok) return reply(h.unique, errno_from_win(GetLastError()));
            return reply(h.unique, 0);
        }
        EntryOut e; int err;
        if (h.opcode == MKDIR) {
            if (!CreateDirectoryW(path.c_str(), nullptr)) return reply(h.unique, errno_from_win(GetLastError()));
            if (!entry_for(child, e, err)) return reply(h.unique, err);
            return reply(h.unique, e);
        }
        CreateIn ci; std::memcpy(&ci, arg, sizeof ci);
        HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
        uint64_t fh = next_fh++; files[fh] = hf;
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
        if (readonly()) return reply(h.unique, E_ROFS);
        WriteIn in; std::memcpy(&in, arg, sizeof in);
        auto it = files.find(in.fh); if (it == files.end()) return reply(h.unique, E_BADF);
        if (alen < sizeof in + in.size) return reply(h.unique, E_INVAL);
        OVERLAPPED ov{}; ov.Offset = static_cast<DWORD>(in.offset); ov.OffsetHigh = static_cast<DWORD>(in.offset >> 32);
        DWORD put = 0;
        if (!WriteFile(it->second, arg + sizeof in, in.size, &put, &ov)) return reply(h.unique, errno_from_win(GetLastError()));
        WriteOut o{put, 0}; return reply(h.unique, o);
    }
    case RELEASE: case FLUSH: case FSYNC: {
        if (!need(sizeof(uint64_t))) return reply(h.unique, E_INVAL);
        uint64_t fh; std::memcpy(&fh, arg, sizeof fh);
        auto it = files.find(fh);
        if (it != files.end()) {
            if (h.opcode == FSYNC) FlushFileBuffers(it->second);
            if (h.opcode == RELEASE) { CloseHandle(it->second); files.erase(it); }
        }
        return reply(h.unique, 0);
    }
    case OPENDIR: {
        if (!node_rel(h.nodeid, rel)) return reply(h.unique, E_NOENT);
        WIN32_FIND_DATAW fd; HANDLE f = FindFirstFileW((full(rel) + L"\\*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) return reply(h.unique, errno_from_win(GetLastError()));
        std::vector<DirEnt> v;
        do { std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue; v.push_back({n, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0}); } while (FindNextFileW(f, &fd));
        FindClose(f);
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
            Dirent d{ino, i + 1, static_cast<uint32_t>(name.size()), all[i].dir ? 4u : 8u};   // DT_DIR / DT_REG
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
        size_t n1; const char* a = name_of(arg + skip, alen - skip, n1);
        size_t n2; const char* b = name_of(arg + skip + n1 + 1, alen - skip - n1 - 1, n2);
        std::wstring from = utf8_to_w(a, n1), to = utf8_to_w(b, n2);
        if (bad_name(from) || bad_name(to)) return reply(h.unique, E_INVAL);
        const std::wstring src = join(rel, from), dst = join(newrel, to);
        if (!MoveFileExW(full(src).c_str(), full(dst).c_str(), MOVEFILE_REPLACE_EXISTING)) return reply(h.unique, errno_from_win(GetLastError()));
        move_paths(src, dst);
        return reply(h.unique, 0);
    }
    case STATFS: {
        ULARGE_INTEGER avail, total, freeb;
        Kstatfs k{}; k.bsize = k.frsize = 4096; k.namelen = 255;
        if (GetDiskFreeSpaceExW(opt.root.c_str(), &avail, &total, &freeb)) { k.blocks = total.QuadPart / 4096; k.bfree = freeb.QuadPart / 4096; k.bavail = avail.QuadPart / 4096; }
        k.files = 1u << 24; k.ffree = 1u << 23;
        return reply(h.unique, k);
    }
    case ACCESS: return reply(h.unique, 0);
    case INTERRUPT: return {};
    default: return reply(h.unique, E_NOSYS);   // symlinks, hard links, xattrs, locks, ioctl, ...
    }
}

FuseServer::FuseServer(ServerOptions o) : impl_(std::make_unique<Impl>(std::move(o))) {}
FuseServer::~FuseServer() = default;
std::vector<uint8_t> FuseServer::handle(const uint8_t* req, size_t len) { std::lock_guard<std::mutex> g(impl_->mu); return impl_->handle(req, len); }

}  // namespace wsm::virtiofs
