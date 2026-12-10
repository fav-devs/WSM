// The WinFsp file system over FuseClient. Every callback turns the Windows path into the Mac client path
// (name_codec), calls the client, and maps the answer back (fs_mapping).
//
// Policies (also in docs/mac-in-windows.md):
//  * Permissions: the Mac decides. Every object has one security descriptor (owner = the Windows user running the
//    service, full access for that user, SYSTEM and Administrators); a file the Mac user cannot write shows
//    FILE_ATTRIBUTE_READONLY, and anything the Mac refuses fails with ACCESS_DENIED. SetSecurity is accepted and
//    ignored (as on FAT), so copy tools that carry ACLs do not fail.
//  * Data handles are opened lazily: Explorer's many "attributes only" opens cost one cached stat and no request; the
//    first Read opens O_RDONLY, the first Write opens O_RDWR (falling back to O_WRONLY).
//  * Case: case-insensitive and case-preserving like APFS. Open/Create return the Mac's spelling (from cached
//    listings), so notifications and the Explorer address bar use the real names.
//  * Locks: byte-range locks and share modes are enforced by WinFsp among Windows programs; the Mac does not see them
//    (as with any network or virtual drive). Programs on both sides editing the same file at once is not coordinated.
//  * Deleting is permanent (no Recycle Bin on this drive; Explorer says so).
//  * Symbolic links are reparse points (IO_REPARSE_TAG_SYMLINK). Targets that stay inside an export are followable;
//    others show as links Windows cannot follow. mklink on the drive creates a Mac symlink.
//  * Change feed: the Mac's FSEvents invalidate the client's caches at once (pump thread); a notifier thread coalesces
//    them for 50 ms, rescans the folders Windows has listed recently and tells Windows what was added, removed or
//    modified (FspFileSystemNotify), which also drops the kernel's cached attributes.
#include "winfsp_fs.hpp"

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#ifndef PNTSTATUS_DEFINED_WSM
#define PNTSTATUS_DEFINED_WSM
typedef NTSTATUS *PNTSTATUS;   /* winfsp.h 2.x uses it; the SDK headers do not always declare it */
#endif
#include <winfsp/winfsp.h>
#include <sddl.h>

#include <algorithm>
#include <cstddef>
#include <chrono>
#include <cstring>
#include <set>

#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/name_codec.hpp"

namespace wsm::macfs {

namespace {

constexpr uint32_t kOpenFlagsRead = 0, kOpenFlagsWrite = 1, kOpenFlagsRdWr = 2;

uint64_t steady_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

NTSTATUS to_nt(int e, bool path = false) { return static_cast<NTSTATUS>(errno_to_ntstatus(e, path)); }

std::u16string_view wview(PCWSTR s) {
    return s ? std::u16string_view(reinterpret_cast<const char16_t*>(s), wcslen(s)) : std::u16string_view();
}

// The symbolic-link form of REPARSE_DATA_BUFFER (ntifs.h; not in every user-mode SDK, so spelled out here).
struct SymlinkReparse {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    ULONG Flags;
    WCHAR PathBuffer[1];
};
constexpr size_t kReparseHeader = 8;                                   // tag + length + reserved
constexpr size_t kSymlinkPathOffset = offsetof(SymlinkReparse, PathBuffer);   // 20
constexpr ULONG kSymlinkRelative = 1;
static_assert(kSymlinkPathOffset == 20, "symlink reparse layout");

// Per open file or directory.
struct FileCtx {
    std::string path;          // Mac client path
    bool dir = false;
    bool link = false;
    std::mutex mu;             // guards the handles and path
    Handle rd, wr;             // lazily opened data handles (fh == 0: not open)
    bool wr_is_rdwr = false;
    PVOID dirbuf = nullptr;    // WinFsp directory buffer
};

}  // namespace

struct MacVolume::Impl {
    static MacVolume* self(FSP_FILE_SYSTEM* fs) { return static_cast<MacVolume*>(fs->UserContext); }

    static bool mac_path(PCWSTR win, std::string& out) {
        auto m = windows_path_to_mac(wview(win));
        if (!m) return false;
        out = std::move(*m);
        return true;
    }

    static void fill_info(MacVolume* v, const Attr& a, const std::string& path, FSP_FSCTL_FILE_INFO* fi) {
        std::memset(fi, 0, sizeof *fi);
        const std::string leaf = leaf_of(path);
        const bool ldir = a.is_link() && v->link_is_dir(path);
        fi->FileAttributes = path.empty() ? FILE_ATTRIBUTE_DIRECTORY : windows_attributes(a, leaf, v->policy_, ldir);
        fi->ReparseTag = a.is_link() ? IO_REPARSE_TAG_SYMLINK : 0;
        fi->FileSize = a.is_dir() ? 0 : a.size;
        fi->AllocationSize = a.is_dir() ? 0 : allocation_size(a);
        fi->CreationTime = unix_ns_to_filetime(a.crtime_ns);
        fi->LastAccessTime = unix_ns_to_filetime(a.atime_ns);
        fi->LastWriteTime = unix_ns_to_filetime(a.mtime_ns);
        fi->ChangeTime = unix_ns_to_filetime(a.ctime_ns);
        fi->IndexNumber = a.ino;
        fi->HardLinks = 0;
    }

    static void set_normalized(MacVolume* v, const std::string& path, FSP_FSCTL_FILE_INFO* fi) {
        FSP_FSCTL_OPEN_FILE_INFO* oi = FspFileSystemGetOpenFileInfo(fi);
        if (!oi->NormalizedName) return;
        auto w = mac_path_to_windows(v->normalized(path));
        if (!w) return;
        const size_t bytes = w->size() * sizeof(WCHAR);
        if (bytes > oi->NormalizedNameSize) return;
        std::memcpy(oi->NormalizedName, w->data(), bytes);
        oi->NormalizedNameSize = static_cast<UINT16>(bytes);
    }

    // Data handle for reading (or writing), opened on first use.
    static int data_handle(MacVolume* v, FileCtx* f, bool write, Handle& out) {
        std::lock_guard<std::mutex> g(f->mu);
        if (write) {
            if (!f->wr.fh) {
                Attr a;
                int r = v->c_.open(f->path, kOpenFlagsRdWr, f->wr, a);
                if (r == -lx::ACCES || r == -lx::PERM) {
                    r = v->c_.open(f->path, kOpenFlagsWrite, f->wr, a);
                    f->wr_is_rdwr = false;
                } else {
                    f->wr_is_rdwr = true;
                }
                if (r) { f->wr = Handle{}; return r; }
                if (!f->wr.fh) return -lx::ISDIR;   // a symlink or directory
            }
            out = f->wr;
            return 0;
        }
        if (f->wr.fh && f->wr_is_rdwr) { out = f->wr; return 0; }
        if (!f->rd.fh) {
            Attr a;
            int r = v->c_.open(f->path, kOpenFlagsRead, f->rd, a);
            if (r) { f->rd = Handle{}; return r; }
            if (!f->rd.fh) return -lx::ISDIR;
        }
        out = f->rd;
        return 0;
    }
    // After an I/O call on a copy of a handle: keep a reopened handle (new session), drop a duplicate.
    static void put_back(MacVolume*, FileCtx* f, Handle& used) {
        std::lock_guard<std::mutex> g(f->mu);
        for (Handle* h : {&f->rd, &f->wr}) {
            if (h->nodeid && h->path == used.path && h->fh != used.fh && used.session > h->session) {
                *h = used;
                return;
            }
        }
    }

    static void release_all(MacVolume* v, FileCtx* f) {
        std::lock_guard<std::mutex> g(f->mu);
        if (f->rd.fh) v->c_.release(f->rd);
        if (f->wr.fh) v->c_.release(f->wr);
        f->rd = Handle{};
        f->wr = Handle{};
    }

    static Handle* any_handle(FileCtx* f) {
        if (f->wr.fh) return &f->wr;
        if (f->rd.fh) return &f->rd;
        return nullptr;
    }

    // ---- reparse points ----------------------------------------------------------------------------------------
    static NTSTATUS reparse_by_name(FSP_FILE_SYSTEM* fs, PVOID, PWSTR FileName, BOOLEAN, PVOID Buffer, PSIZE_T PSize) {
        MacVolume* v = self(fs);
        std::string p;
        if (!mac_path(FileName, p)) return STATUS_OBJECT_NAME_INVALID;
        Attr a;
        int r = v->c_.stat(p, a);
        if (r) return to_nt(r);
        if (!a.is_link()) return STATUS_NOT_A_REPARSE_POINT;
        if (!Buffer) return STATUS_SUCCESS;
        return fill_reparse(v, p, Buffer, PSize);
    }

    static NTSTATUS fill_reparse(MacVolume* v, const std::string& path, PVOID Buffer, PSIZE_T PSize) {
        std::u16string target;
        bool absolute = false;
        if (!v->link_target(path, target, absolute)) return STATUS_IO_REPARSE_DATA_INVALID;
        std::u16string subst, print;
        if (absolute) {
            std::u16string mount(reinterpret_cast<const char16_t*>(v->o_.mount.c_str()));
            print = mount + target;
            subst = u"\\??\\" + print;
        } else {
            subst = print = target;
        }
        const size_t sb = subst.size() * 2, pb = print.size() * 2;
        const size_t need = kSymlinkPathOffset + sb + pb;
        if (need - kReparseHeader > 0xFFFF) return STATUS_IO_REPARSE_DATA_INVALID;
        if (*PSize < need) return STATUS_BUFFER_TOO_SMALL;
        auto* rd = static_cast<SymlinkReparse*>(Buffer);
        std::memset(rd, 0, need);
        rd->ReparseTag = IO_REPARSE_TAG_SYMLINK;
        rd->ReparseDataLength = static_cast<USHORT>(need - kReparseHeader);
        rd->SubstituteNameOffset = 0;
        rd->SubstituteNameLength = static_cast<USHORT>(sb);
        rd->PrintNameOffset = static_cast<USHORT>(sb);
        rd->PrintNameLength = static_cast<USHORT>(pb);
        rd->Flags = absolute ? 0 : kSymlinkRelative;
        auto* pbuf = reinterpret_cast<uint8_t*>(rd->PathBuffer);
        std::memcpy(pbuf, subst.data(), sb);
        std::memcpy(pbuf + sb, print.data(), pb);
        *PSize = need;
        return STATUS_SUCCESS;
    }

    // ---- callbacks -----------------------------------------------------------------------------------------------
    static NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* vi) {
        MacVolume* v = self(fs);
        Statfs s;
        std::memset(vi, 0, sizeof *vi);
        if (v->c_.statfs(s) == 0) {
            const uint64_t unit = s.frsize ? s.frsize : s.bsize;
            vi->TotalSize = s.blocks * unit;
            vi->FreeSize = s.bavail * unit;
        }
        const size_t n = std::min<size_t>(v->o_.label.size(), 32);
        std::memcpy(vi->VolumeLabel, v->o_.label.data(), n * sizeof(WCHAR));
        vi->VolumeLabelLength = static_cast<UINT16>(n * sizeof(WCHAR));
        return STATUS_SUCCESS;
    }

    static NTSTATUS SetVolumeLabel(FSP_FILE_SYSTEM*, PWSTR, FSP_FSCTL_VOLUME_INFO*) { return STATUS_INVALID_DEVICE_REQUEST; }

    static NTSTATUS copy_sd(MacVolume* v, PSECURITY_DESCRIPTOR sd, SIZE_T* psize) {
        if (!psize) return STATUS_SUCCESS;
        if (*psize < v->sd_.size()) { *psize = v->sd_.size(); return STATUS_BUFFER_OVERFLOW; }
        *psize = v->sd_.size();
        if (sd) std::memcpy(sd, v->sd_.data(), v->sd_.size());
        return STATUS_SUCCESS;
    }

    static NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM* fs, PWSTR FileName, PUINT32 PFileAttributes,
                                      PSECURITY_DESCRIPTOR sd, SIZE_T* psize) {
        MacVolume* v = self(fs);
        std::string p;
        if (!mac_path(FileName, p)) return STATUS_OBJECT_NAME_INVALID;
        Attr a;
        int r = v->c_.stat(p, a);
        if (r == -lx::NOENT || r == -lx::NOTDIR) {
            // A symlink earlier in the path: let Windows resolve it.
            if (FspFileSystemFindReparsePoint(fs, reparse_by_name, nullptr, FileName, PFileAttributes)) return STATUS_REPARSE;
            Attr pa;
            const bool parent_missing = !p.empty() && !parent_of(p).empty() && v->c_.stat(parent_of(p), pa) != 0;
            return to_nt(r, parent_missing || r == -lx::NOTDIR);
        }
        if (r) return to_nt(r);
        if (PFileAttributes) {
            const bool ldir = a.is_link() && v->link_is_dir(p);
            *PFileAttributes = p.empty() ? FILE_ATTRIBUTE_DIRECTORY : windows_attributes(a, leaf_of(p), v->policy_, ldir);
        }
        return copy_sd(v, sd, psize);
    }

    static NTSTATUS Create(FSP_FILE_SYSTEM* fs, PWSTR FileName, UINT32 CreateOptions, UINT32, UINT32 FileAttributes,
                           PSECURITY_DESCRIPTOR, UINT64, PVOID* PFileContext, FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        std::string p;
        if (!mac_path(FileName, p) || p.empty()) return STATUS_OBJECT_NAME_INVALID;
        if (v->fixed(p)) return STATUS_ACCESS_DENIED;   // the root holds only the exports
        auto f = std::make_unique<FileCtx>();
        f->path = p;
        Attr a;
        int r;
        const bool ro = (FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
        if (CreateOptions & FILE_DIRECTORY_FILE) {
            r = v->c_.mkdir(p, 0755, a);
            f->dir = true;
        } else {
            r = v->c_.create(p, ro ? 0444 : 0644, kOpenFlagsRdWr, f->wr, a);
            f->wr_is_rdwr = true;
        }
        if (r) return to_nt(r, r == -lx::NOENT);
        if ((FileAttributes & FILE_ATTRIBUTE_HIDDEN) && !(leaf_of(p)[0] == '.' && v->policy_.hide_dotfiles)) {
            SetAttr s; s.set_hidden = true; s.hidden = true;
            Attr out;
            if (v->c_.setattr(p, f->wr.fh ? &f->wr : nullptr, s, out) == 0) a = out;
        }
        fill_info(v, a, p, FileInfo);
        set_normalized(v, p, FileInfo);
        std::lock_guard<std::mutex> g(v->st_mu_);
        v->st_.opens++;
        *PFileContext = f.release();
        return STATUS_SUCCESS;
    }

    static NTSTATUS Open(FSP_FILE_SYSTEM* fs, PWSTR FileName, UINT32, UINT32, PVOID* PFileContext,
                         FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        std::string p;
        if (!mac_path(FileName, p)) return STATUS_OBJECT_NAME_INVALID;
        Attr a;
        int r = v->c_.stat(p, a);
        if (r) {
            Attr pa;
            const bool parent_missing = r == -lx::NOENT && !parent_of(p).empty() && v->c_.stat(parent_of(p), pa) != 0;
            return to_nt(r, parent_missing || r == -lx::NOTDIR);
        }
        auto f = std::make_unique<FileCtx>();
        f->path = p;
        f->dir = p.empty() || a.is_dir();
        f->link = a.is_link();
        fill_info(v, a, p, FileInfo);
        set_normalized(v, p, FileInfo);
        {
            std::lock_guard<std::mutex> g(v->st_mu_);
            v->st_.opens++;
        }
        *PFileContext = f.release();
        return STATUS_SUCCESS;
    }

    static NTSTATUS Overwrite(FSP_FILE_SYSTEM* fs, PVOID ctx, UINT32 FileAttributes, BOOLEAN Replace, UINT64,
                              FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        Handle h;
        int r = data_handle(v, f, true, h);
        if (r) return to_nt(r);
        SetAttr s;
        s.set_size = true; s.size = 0;
        Attr cur;
        if (v->c_.stat(f->path, cur) == 0) {
            const bool want_hidden = (FileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            if (Replace ? want_hidden != cur.hidden_flag() : (want_hidden && !cur.hidden_flag())) {
                s.set_hidden = true; s.hidden = want_hidden;
            }
        }
        Attr out;
        r = v->c_.setattr(f->path, &h, s, out);
        put_back(v, f, h);
        if (r) return to_nt(r);
        fill_info(v, out, f->path, FileInfo);
        return STATUS_SUCCESS;
    }

    static void Cleanup(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR, ULONG Flags) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        if (!(Flags & FspCleanupDelete)) return;
        release_all(v, f);
        std::string p;
        { std::lock_guard<std::mutex> g(f->mu); p = f->path; }
        if (v->fixed(p)) return;   // never the root or an export
        if (f->dir) {
            int r = v->c_.rmdir(p);
            if (r == -lx::NOTEMPTY) {
                // Only hidden Mac housekeeping files left (Windows saw the folder as empty): remove the usual one.
                v->c_.unlink(join_path(p, ".DS_Store"));
                v->c_.rmdir(p);
            }
        } else {
            v->c_.unlink(p);
        }
    }

    static void Close(FSP_FILE_SYSTEM* fs, PVOID ctx) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        release_all(v, f);
        if (f->dirbuf) FspFileSystemDeleteDirectoryBuffer(&f->dirbuf);
        delete f;
    }

    static NTSTATUS Read(FSP_FILE_SYSTEM* fs, PVOID ctx, PVOID Buffer, UINT64 Offset, ULONG Length, PULONG PBytes) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        *PBytes = 0;
        if (f->dir) return STATUS_INVALID_DEVICE_REQUEST;
        Handle h;
        int r = data_handle(v, f, false, h);
        if (r) return to_nt(r);
        uint32_t got = 0;
        r = v->c_.read(h, Offset, static_cast<uint8_t*>(Buffer), Length, got);
        put_back(v, f, h);
        if (r) return to_nt(r);
        if (got == 0 && Length > 0) return STATUS_END_OF_FILE;
        *PBytes = got;
        std::lock_guard<std::mutex> g(v->st_mu_);
        v->st_.reads++;
        v->st_.bytes_read += got;
        return STATUS_SUCCESS;
    }

    static NTSTATUS Write(FSP_FILE_SYSTEM* fs, PVOID ctx, PVOID Buffer, UINT64 Offset, ULONG Length,
                          BOOLEAN WriteToEndOfFile, BOOLEAN ConstrainedIo, PULONG PBytes, FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        *PBytes = 0;
        if (f->dir) return STATUS_INVALID_DEVICE_REQUEST;
        Handle h;
        int r = data_handle(v, f, true, h);
        if (r) return to_nt(r);
        if (WriteToEndOfFile || ConstrainedIo) {
            Attr a;
            r = v->c_.stat(f->path, a);
            if (r) { put_back(v, f, h); return to_nt(r); }
            if (ConstrainedIo) {
                if (Offset >= a.size) { put_back(v, f, h); fill_info(v, a, f->path, FileInfo); return STATUS_SUCCESS; }
                if (Offset + Length > a.size) Length = static_cast<ULONG>(a.size - Offset);
            } else {
                Offset = a.size;
            }
        }
        uint32_t put = 0;
        r = v->c_.write(h, Offset, static_cast<const uint8_t*>(Buffer), Length, put);
        put_back(v, f, h);
        if (r) return to_nt(r);
        *PBytes = put;
        Attr a;
        r = v->c_.stat(f->path, a);
        if (r) return to_nt(r);
        fill_info(v, a, f->path, FileInfo);
        std::lock_guard<std::mutex> g(v->st_mu_);
        v->st_.writes++;
        v->st_.bytes_written += put;
        return STATUS_SUCCESS;
    }

    static NTSTATUS Flush(FSP_FILE_SYSTEM* fs, PVOID ctx, FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        if (!ctx) return STATUS_SUCCESS;   // the whole volume: every write already reached the Mac
        auto* f = static_cast<FileCtx*>(ctx);
        Handle h;
        bool have = false;
        {
            std::lock_guard<std::mutex> g(f->mu);
            if (f->wr.fh) { h = f->wr; have = true; }
        }
        if (have) {
            int r = v->c_.fsync(h);
            put_back(v, f, h);
            if (r && r != -lx::NOSYS) return to_nt(r);
        }
        Attr a;
        int r = v->c_.stat(f->path, a);
        if (r) return to_nt(r);
        fill_info(v, a, f->path, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS GetFileInfo(FSP_FILE_SYSTEM* fs, PVOID ctx, FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        std::string p;
        { std::lock_guard<std::mutex> g(f->mu); p = f->path; }
        Attr a;
        int r = v->c_.stat(p, a);
        if (r) return to_nt(r);
        fill_info(v, a, p, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM* fs, PVOID ctx, UINT32 FileAttributes, UINT64 CreationTime,
                                 UINT64 LastAccessTime, UINT64 LastWriteTime, UINT64, FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        std::string p;
        { std::lock_guard<std::mutex> g(f->mu); p = f->path; }
        if (v->fixed(p)) {   // the root and the exports themselves: nothing to change
            Attr a;
            int r = v->c_.stat(p, a);
            if (r) return to_nt(r);
            fill_info(v, a, p, FileInfo);
            return STATUS_SUCCESS;
        }
        Attr cur;
        int r = v->c_.stat(p, cur);
        if (r) return to_nt(r);
        SetAttr s;
        // 0 = leave unchanged; (UINT64)-1 = "stop updating this time" (Windows 8+), also unchanged here.
        auto valid = [](UINT64 t) { return t != 0 && t != UINT64_MAX; };
        if (valid(CreationTime)) { s.set_crtime = true; s.crtime_ns = filetime_to_unix_ns(CreationTime); }
        if (valid(LastAccessTime)) { s.set_atime = true; s.atime_ns = filetime_to_unix_ns(LastAccessTime); }
        if (valid(LastWriteTime)) { s.set_mtime = true; s.mtime_ns = filetime_to_unix_ns(LastWriteTime); }
        if (FileAttributes != INVALID_FILE_ATTRIBUTES) {
            if (!cur.is_dir() && !cur.is_link()) {
                const bool want_ro = (FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
                const bool is_ro = (cur.mode & 0222u) == 0;
                if (want_ro != is_ro) { s.set_mode = true; s.mode = mode_for_readonly(cur.mode, want_ro) & 07777u; }
            }
            const bool want_hidden = (FileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            const bool implicit = v->policy_.hide_dotfiles && leaf_of(p)[0] == '.';
            if (want_hidden != cur.hidden_flag() && !(want_hidden && implicit)) { s.set_hidden = true; s.hidden = want_hidden; }
        }
        Attr out = cur;
        if (s.set_mode || s.set_size || s.set_atime || s.set_mtime || s.set_crtime || s.set_hidden) {
            Handle* h;
            Handle copy;
            {
                std::lock_guard<std::mutex> g(f->mu);
                h = any_handle(f);
                if (h) copy = *h;
            }
            r = v->c_.setattr(p, h ? &copy : nullptr, s, out);
            if (h) put_back(v, f, copy);
            if (r) return to_nt(r);
        }
        fill_info(v, out, p, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS SetFileSize(FSP_FILE_SYSTEM* fs, PVOID ctx, UINT64 NewSize, BOOLEAN SetAllocationSize,
                                FSP_FSCTL_FILE_INFO* FileInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        if (f->dir) return STATUS_INVALID_DEVICE_REQUEST;
        Attr cur;
        int r = v->c_.stat(f->path, cur);
        if (r) return to_nt(r);
        // Allocation size only matters when it cuts the file (preallocation is not passed on).
        if (SetAllocationSize && NewSize >= cur.size) { fill_info(v, cur, f->path, FileInfo); return STATUS_SUCCESS; }
        Handle h;
        r = data_handle(v, f, true, h);
        if (r) return to_nt(r);
        SetAttr s;
        s.set_size = true; s.size = NewSize;
        Attr out;
        r = v->c_.setattr(f->path, &h, s, out);
        put_back(v, f, h);
        if (r) return to_nt(r);
        fill_info(v, out, f->path, FileInfo);
        return STATUS_SUCCESS;
    }

    static NTSTATUS CanDelete(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        if (v->fixed(f->path)) return STATUS_ACCESS_DENIED;   // root, exports
        if (v->o_.read_only) return STATUS_MEDIA_WRITE_PROTECTED;
        if (f->dir) {
            std::vector<Entry> e;
            int r = v->c_.list(f->path, e);
            if (r) return to_nt(r);
            if (!e.empty()) return STATUS_DIRECTORY_NOT_EMPTY;
        }
        return STATUS_SUCCESS;
    }

    static NTSTATUS Rename(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR FileName, PWSTR NewFileName, BOOLEAN ReplaceIfExists) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        std::string from, to;
        if (!mac_path(FileName, from) || !mac_path(NewFileName, to)) return STATUS_OBJECT_NAME_INVALID;
        if (v->fixed(from) || v->fixed(to)) return STATUS_ACCESS_DENIED;   // exports are fixed
        if (fold_key_utf8(from) != fold_key_utf8(to)) {   // a case-only rename replaces itself, which is fine
            Attr t;
            if (v->c_.stat(to, t) == 0) {
                if (!ReplaceIfExists) return STATUS_OBJECT_NAME_COLLISION;
                if (t.is_dir()) return STATUS_ACCESS_DENIED;   // Windows never replaces a directory
            }
        }
        int r = v->c_.rename(from, to, ReplaceIfExists != 0);
        if (r) return to_nt(r, r == -lx::NOENT);
        std::lock_guard<std::mutex> g(f->mu);
        f->path = to;
        if (f->rd.nodeid) f->rd.path = to;
        if (f->wr.nodeid) f->wr.path = to;
        return STATUS_SUCCESS;
    }

    static NTSTATUS GetSecurity(FSP_FILE_SYSTEM* fs, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T* psize) {
        return copy_sd(self(fs), sd, psize);
    }
    static NTSTATUS SetSecurity(FSP_FILE_SYSTEM*, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) {
        return STATUS_SUCCESS;   // accepted and ignored: the Mac's permissions decide
    }

    static bool add_dir_entry(MacVolume* v, FileCtx* f, std::u16string_view wname, const Attr& a, const std::string& child,
                              NTSTATUS& st) {
        union {
            UINT8 b[sizeof(FSP_FSCTL_DIR_INFO) + 1024 * sizeof(WCHAR)];
            FSP_FSCTL_DIR_INFO d;
        } u;
        if (wname.size() > 1024) return true;   // cannot be named from Windows anyway
        std::memset(&u.d, 0, sizeof u.d);
        u.d.Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + wname.size() * sizeof(WCHAR));
        fill_info(v, a, child, &u.d.FileInfo);
        std::memcpy(u.d.FileNameBuf, wname.data(), wname.size() * sizeof(WCHAR));
        return FspFileSystemFillDirectoryBuffer(&f->dirbuf, &u.d, &st) != FALSE;
    }

    static NTSTATUS ReadDirectory(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR, PWSTR Marker, PVOID Buffer, ULONG Length,
                                  PULONG PBytes) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        NTSTATUS st = STATUS_SUCCESS;
        if (FspFileSystemAcquireDirectoryBuffer(&f->dirbuf, Marker == nullptr, &st)) {
            std::vector<Entry> entries;
            int r = v->c_.list(f->path, entries);
            if (r) {
                FspFileSystemReleaseDirectoryBuffer(&f->dirbuf);
                return to_nt(r);
            }
            v->remember_listing(f->path, entries);
            bool ok = true;
            if (!f->path.empty()) {
                Attr self_a, parent_a;
                if (v->c_.stat(f->path, self_a) == 0) {
                    ok = add_dir_entry(v, f, u".", self_a, f->path, st);
                    if (ok && v->c_.stat(parent_of(f->path), parent_a) != 0) parent_a = self_a;
                    if (ok) ok = add_dir_entry(v, f, u"..", parent_a, parent_of(f->path), st);
                }
            }
            for (size_t i = 0; ok && i < entries.size(); ++i) {
                auto w = mac_to_windows(entries[i].name);
                if (!w) continue;   // not valid UTF-8: cannot be shown
                ok = add_dir_entry(v, f, *w, entries[i].attr, join_path(f->path, entries[i].name), st);
            }
            FspFileSystemReleaseDirectoryBuffer(&f->dirbuf);
        }
        if (!NT_SUCCESS(st)) return st;
        FspFileSystemReadDirectoryBuffer(&f->dirbuf, Marker, Buffer, Length, PBytes);
        return STATUS_SUCCESS;
    }

    static NTSTATUS GetDirInfoByName(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR FileName, FSP_FSCTL_DIR_INFO* DirInfo) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        auto leaf = windows_to_mac(wview(FileName));
        if (!leaf) return STATUS_OBJECT_NAME_NOT_FOUND;
        const std::string child = join_path(f->path, *leaf);
        Attr a;
        int r = v->c_.stat(child, a);
        if (r) return to_nt(r);
        std::string real = *leaf;
        v->c_.real_name(f->path, *leaf, real);
        auto w = mac_to_windows(real);
        if (!w || w->size() > 255 * 3) return STATUS_OBJECT_NAME_NOT_FOUND;
        DirInfo->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + w->size() * sizeof(WCHAR));
        fill_info(v, a, child, &DirInfo->FileInfo);
        std::memcpy(DirInfo->FileNameBuf, w->data(), w->size() * sizeof(WCHAR));
        return STATUS_SUCCESS;
    }

    static NTSTATUS ResolveReparsePoints(FSP_FILE_SYSTEM* fs, PWSTR FileName, UINT32 ReparsePointIndex,
                                         BOOLEAN ResolveLastPathComponent, PIO_STATUS_BLOCK PIoStatus, PVOID Buffer,
                                         PSIZE_T PSize) {
        return FspFileSystemResolveReparsePoints(fs, reparse_by_name, nullptr, FileName, ReparsePointIndex,
                                                 ResolveLastPathComponent, PIoStatus, Buffer, PSize);
    }

    static NTSTATUS GetReparsePoint(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR, PVOID Buffer, PSIZE_T PSize) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        Attr a;
        int r = v->c_.stat(f->path, a);
        if (r) return to_nt(r);
        if (!a.is_link()) return STATUS_NOT_A_REPARSE_POINT;
        return fill_reparse(v, f->path, Buffer, PSize);
    }

    // mklink: Windows creates an empty file or directory, then sets the reparse data on it. The placeholder is
    // replaced by a Mac symlink.
    static NTSTATUS SetReparsePoint(FSP_FILE_SYSTEM* fs, PVOID ctx, PWSTR, PVOID Buffer, SIZE_T Size) {
        MacVolume* v = self(fs);
        auto* f = static_cast<FileCtx*>(ctx);
        auto* rd = static_cast<const SymlinkReparse*>(Buffer);
        if (Size < kSymlinkPathOffset) return STATUS_IO_REPARSE_DATA_INVALID;
        if (rd->ReparseTag != IO_REPARSE_TAG_SYMLINK) return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
        const auto& s = *rd;
        const size_t base = kSymlinkPathOffset;
        if (base + s.SubstituteNameOffset + s.SubstituteNameLength > Size || (s.SubstituteNameLength & 1))
            return STATUS_IO_REPARSE_DATA_INVALID;
        std::u16string_view target(reinterpret_cast<const char16_t*>(
                                       reinterpret_cast<const uint8_t*>(s.PathBuffer) + s.SubstituteNameOffset),
                                   s.SubstituteNameLength / 2);
        std::vector<ExportRoot> roots;
        { std::lock_guard<std::mutex> g(v->roots_mu_); roots = v->roots_; }
        std::string mac_target;
        // An absolute target names a drive; only this drive's mount point can be translated.
        std::u16string t(target);
        if (!(s.Flags & kSymlinkRelative)) {
            std::u16string mount(reinterpret_cast<const char16_t*>(v->o_.mount.c_str()));
            std::u16string bare = t;
            if (bare.rfind(u"\\??\\", 0) == 0) bare = bare.substr(4);
            if (bare.size() < mount.size() || fold_key(bare.substr(0, mount.size())) != fold_key(mount))
                return STATUS_IO_REPARSE_DATA_INVALID;   // points to another drive: the Mac cannot follow it
            t = bare.substr(mount.size());
            if (t.empty()) t = u"\\";
        }
        if (!windows_target_to_mac(f->path, t, roots.data(), roots.size(), mac_target)) return STATUS_IO_REPARSE_DATA_INVALID;
        Attr a;
        int r = v->c_.stat(f->path, a);
        if (r) return to_nt(r);
        if (a.is_link()) return STATUS_IO_REPARSE_DATA_INVALID;   // already a link
        if (!a.is_dir() && a.size != 0) return STATUS_IO_REPARSE_DATA_INVALID;   // only empty placeholders
        release_all(v, f);
        r = a.is_dir() ? v->c_.rmdir(f->path) : v->c_.unlink(f->path);
        if (r) return to_nt(r);
        Attr out;
        r = v->c_.symlink(f->path, mac_target, out);
        if (r) return to_nt(r);
        f->link = true;
        f->dir = false;
        { std::lock_guard<std::mutex> g(v->link_mu_); v->links_.erase(fold_key_utf8(f->path)); }
        return STATUS_SUCCESS;
    }

    static NTSTATUS DeleteReparsePoint(FSP_FILE_SYSTEM*, PVOID, PWSTR, PVOID, SIZE_T) {
        return STATUS_INVALID_DEVICE_REQUEST;   // delete the link itself instead
    }

    static FSP_FILE_SYSTEM_INTERFACE iface() {
        FSP_FILE_SYSTEM_INTERFACE i;
        std::memset(&i, 0, sizeof i);
        i.GetVolumeInfo = GetVolumeInfo;
        i.SetVolumeLabel = SetVolumeLabel;
        i.GetSecurityByName = GetSecurityByName;
        i.Create = Create;
        i.Open = Open;
        i.Overwrite = Overwrite;
        i.Cleanup = Cleanup;
        i.Close = Close;
        i.Read = Read;
        i.Write = Write;
        i.Flush = Flush;
        i.GetFileInfo = GetFileInfo;
        i.SetBasicInfo = SetBasicInfo;
        i.SetFileSize = SetFileSize;
        i.CanDelete = CanDelete;
        i.Rename = Rename;
        i.GetSecurity = GetSecurity;
        i.SetSecurity = SetSecurity;
        i.ReadDirectory = ReadDirectory;
        i.ResolveReparsePoints = ResolveReparsePoints;
        i.GetReparsePoint = GetReparsePoint;
        i.SetReparsePoint = SetReparsePoint;
        i.DeleteReparsePoint = DeleteReparsePoint;
        i.GetDirInfoByName = GetDirInfoByName;
        return i;
    }
};

namespace {
FSP_FILE_SYSTEM_INTERFACE g_iface = MacVolume::Impl::iface();

// Owner and full access: the user running the service, SYSTEM and Administrators.
bool build_sd(std::vector<uint8_t>& out) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD n = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &n);
    std::vector<uint8_t> buf(n ? n : 1);
    const bool ok = GetTokenInformation(tok, TokenUser, buf.data(), n, &n) != 0;
    CloseHandle(tok);
    if (!ok) return false;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &sid)) return false;
    std::wstring sddl = L"O:" + std::wstring(sid) + L"G:" + std::wstring(sid) + L"D:P(A;;FA;;;" + std::wstring(sid) +
                        L")(A;;FA;;;SY)(A;;FA;;;BA)";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    ULONG size = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, &size)) return false;
    out.assign(static_cast<uint8_t*>(sd), static_cast<uint8_t*>(sd) + size);
    LocalFree(sd);
    return true;
}
}  // namespace

MacVolume::MacVolume(FuseClient& c, VolumeOptions o) : c_(c), o_(std::move(o)) {
    policy_.hide_dotfiles = o_.hide_dotfiles;
    policy_.read_only = o_.read_only;
}

MacVolume::~MacVolume() { stop(); }

uint32_t MacVolume::start(std::string& err) {
    if (fs_) return 0;
    if (!build_sd(sd_)) { err = "cannot build the security descriptor"; return static_cast<uint32_t>(STATUS_UNSUCCESSFUL); }
    FSP_FSCTL_VOLUME_PARAMS vp;
    std::memset(&vp, 0, sizeof vp);
    vp.Version = sizeof vp;
    vp.SectorSize = 4096;
    vp.SectorsPerAllocationUnit = 1;
    vp.MaxComponentLength = 255;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    vp.VolumeCreationTime = (static_cast<UINT64>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    vp.VolumeSerialNumber = static_cast<UINT32>(vp.VolumeCreationTime / (10000ULL * 1000ULL));
    vp.FileInfoTimeout = o_.file_info_timeout_ms;
    vp.DirInfoTimeoutValid = 1;
    vp.DirInfoTimeout = o_.file_info_timeout_ms;
    vp.VolumeInfoTimeoutValid = 1;
    vp.VolumeInfoTimeout = 5000;
    vp.CaseSensitiveSearch = 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 0;
    vp.ReparsePoints = 1;
    vp.ReparsePointsAccessCheck = 0;
    vp.NamedStreams = 0;
    vp.ExtendedAttributes = 0;
    vp.ReadOnlyVolume = o_.read_only ? 1 : 0;
    vp.PostCleanupWhenModifiedOnly = 1;
    vp.PassQueryDirectoryFileName = 1;
    vp.UmFileContextIsUserContext2 = 1;
    wcscpy_s(vp.FileSystemName, sizeof vp.FileSystemName / sizeof(WCHAR), L"WSMMacFS");

    FSP_FILE_SYSTEM* fs = nullptr;
    NTSTATUS st = FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &vp, &g_iface, &fs);
    if (!NT_SUCCESS(st)) { err = "WinFsp could not create the volume"; return static_cast<uint32_t>(st); }
    fs->UserContext = this;
    st = FspFileSystemSetMountPoint(fs, const_cast<PWSTR>(o_.mount.c_str()));
    if (!NT_SUCCESS(st)) {
        err = "cannot mount on the chosen drive letter or folder (in use, or the folder already exists)";
        FspFileSystemDelete(fs);
        return static_cast<uint32_t>(st);
    }
    {
        std::lock_guard<std::mutex> g(q_mu_);
        quit_ = false;
    }
    fs_ = fs;
    if (o_.change_feed) notifier_ = std::thread([this] { notifier(); });
    st = FspFileSystemStartDispatcher(fs, 0);
    if (!NT_SUCCESS(st)) {
        err = "WinFsp could not start its dispatcher";
        stop();
        return static_cast<uint32_t>(st);
    }
    return 0;
}

void MacVolume::stop() {
    {
        std::lock_guard<std::mutex> g(q_mu_);
        quit_ = true;
    }
    q_cv_.notify_all();
    if (notifier_.joinable()) notifier_.join();
    if (!fs_) return;
    auto* fs = static_cast<FSP_FILE_SYSTEM*>(fs_);
    FspFileSystemStopDispatcher(fs);
    FspFileSystemDelete(fs);   // also removes the mount point
    fs_ = nullptr;
}

void MacVolume::set_export_roots(std::vector<ExportRoot> roots) {
    std::lock_guard<std::mutex> g(roots_mu_);
    roots_ = std::move(roots);
}

VolumeStats MacVolume::stats() const {
    std::lock_guard<std::mutex> g(st_mu_);
    return st_;
}

std::string MacVolume::normalized(const std::string& p) {
    if (p.empty()) return p;
    std::string out, dir;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string comp = p.substr(i, j - i), real;
        if (c_.real_name(dir, comp, real)) comp = real;
        out = out.empty() ? comp : out + "/" + comp;
        dir = out;
        i = j + 1;
    }
    return out;
}

bool MacVolume::link_target(const std::string& link_path, std::u16string& win_target, bool& absolute) {
    std::string t;
    if (c_.readlink(link_path, t)) return false;
    std::vector<ExportRoot> roots;
    { std::lock_guard<std::mutex> g(roots_mu_); roots = roots_; }
    return link_target_to_windows(link_path, t, roots.data(), roots.size(), win_target, absolute);
}

bool MacVolume::link_is_dir(const std::string& link_path) {
    const std::string key = fold_key_utf8(link_path);
    const uint64_t now = steady_ms();
    {
        std::lock_guard<std::mutex> g(link_mu_);
        auto it = links_.find(key);
        if (it != links_.end() && it->second.exp > now) return it->second.is_dir;
    }
    bool is_dir = false;
    std::u16string w;
    bool absolute = false;
    if (link_target(link_path, w, absolute)) {
        std::string target;
        if (absolute) {
            if (auto m = windows_path_to_mac(w)) target = *m;
        } else {
            // relative: resolve against the link's folder
            std::string base = parent_of(link_path);
            std::string rel;
            std::string tmp;
            if (!c_.readlink(link_path, tmp)) rel = tmp;
            std::vector<std::string> parts;
            auto push = [&](const std::string& s) {
                size_t i = 0;
                while (i <= s.size()) {
                    size_t j = s.find('/', i);
                    if (j == std::string::npos) j = s.size();
                    std::string c = s.substr(i, j - i);
                    if (c == "..") { if (!parts.empty()) parts.pop_back(); }
                    else if (!c.empty() && c != ".") parts.push_back(c);
                    i = j + 1;
                }
            };
            push(base);
            push(rel);
            for (auto& c : parts) target = target.empty() ? c : target + "/" + c;
        }
        Attr a;
        if (!target.empty() && c_.stat(target, a) == 0) is_dir = a.is_dir();
    }
    std::lock_guard<std::mutex> g(link_mu_);
    if (links_.size() > 4096) links_.clear();
    links_[key] = LinkInfo{is_dir, now + 5000};
    return is_dir;
}

// ---- change feed --------------------------------------------------------------------------------------------------

void MacVolume::remember_listing(const std::string& dir, const std::vector<Entry>& entries) {
    if (!o_.change_feed) return;
    PresentedDir d;
    d.mac_path = dir;
    d.used_ms = steady_ms();
    d.names.reserve(entries.size());
    for (auto& e : entries) d.names.emplace(e.name, e.attr.is_dir());
    std::lock_guard<std::mutex> g(pres_mu_);
    if (presented_.size() >= 512) {
        // forget the least recently listed quarter
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& [k, p] : presented_) v.emplace_back(p.used_ms, k);
        std::sort(v.begin(), v.end());
        for (size_t i = 0; i < v.size() / 4; ++i) presented_.erase(v[i].second);
    }
    presented_[fold_key_utf8(dir)] = std::move(d);
}

void MacVolume::on_change(const std::string& path, uint32_t kind) {
    // Caches first, right here, so the next Windows request already sees the change.
    if (kind == 3) c_.invalidate_all();
    else c_.invalidate(path, kind == 2);
    {
        std::lock_guard<std::mutex> g(link_mu_);
        links_.clear();
    }
    std::lock_guard<std::mutex> g(q_mu_);
    if (kind == 3 || queue_.size() >= 4096) { q_all_ = true; queue_.clear(); }
    else if (!q_all_) queue_.push_back(Change{path, kind});
    q_cv_.notify_one();
}

void MacVolume::notifier() {
    std::unique_lock<std::mutex> g(q_mu_);
    for (;;) {
        q_cv_.wait(g, [&] { return quit_ || q_all_ || !queue_.empty(); });
        if (quit_) return;
        // Coalesce bursts (a build, a large copy on the Mac) for 50 ms.
        q_cv_.wait_for(g, std::chrono::milliseconds(50), [&] { return quit_; });
        if (quit_) return;
        std::vector<Change> batch;
        if (q_all_) batch.push_back(Change{"", 3});
        else batch.assign(queue_.begin(), queue_.end());
        queue_.clear();
        q_all_ = false;
        g.unlock();
        process(batch);
        g.lock();
    }
}

void MacVolume::rescan(const std::string& key, std::vector<std::pair<std::u16string, uint32_t>>& actions,
                       std::vector<uint32_t>& filters) {
    PresentedDir old;
    {
        std::lock_guard<std::mutex> g(pres_mu_);
        auto it = presented_.find(key);
        if (it == presented_.end()) return;
        old = it->second;
    }
    std::vector<Entry> now;
    if (c_.list(old.mac_path, now) != 0) {
        std::lock_guard<std::mutex> g(pres_mu_);
        presented_.erase(key);   // gone (or offline): Windows finds out on its next request
        return;
    }
    {
        std::lock_guard<std::mutex> g(st_mu_);
        st_.rescans++;
    }
    std::unordered_map<std::string, bool> seen;
    seen.reserve(now.size());
    for (auto& e : now) {
        seen.emplace(e.name, e.attr.is_dir());
        if (old.names.count(e.name)) continue;
        if (auto w = mac_path_to_windows(join_path(old.mac_path, e.name))) {
            actions.emplace_back(*w, FILE_ACTION_ADDED);
            filters.push_back(e.attr.is_dir() ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME);
        }
    }
    for (auto& [name, is_dir] : old.names) {
        if (seen.count(name)) continue;
        if (auto w = mac_path_to_windows(join_path(old.mac_path, name))) {
            actions.emplace_back(*w, FILE_ACTION_REMOVED);
            filters.push_back(is_dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME);
        }
    }
    remember_listing(old.mac_path, now);
}

void MacVolume::process(std::vector<Change>& batch) {
    auto* fs = static_cast<FSP_FILE_SYSTEM*>(fs_);
    if (!fs) return;
    std::vector<std::pair<std::u16string, uint32_t>> actions;
    std::vector<uint32_t> filters;
    std::set<std::string> dirs;       // folded keys of presented folders to rescan
    std::set<std::string> modified;   // Mac paths that changed in place
    bool all = false;
    for (auto& c : batch) {
        if (c.kind == 3) { all = true; break; }
        if (!c.path.empty()) {
            modified.insert(c.path);
            dirs.insert(fold_key_utf8(parent_of(c.path)));
        }
        if (c.kind == 2 || c.path.empty()) {
            const std::string k = fold_key_utf8(c.path);
            std::lock_guard<std::mutex> g(pres_mu_);
            for (auto& [pk, p] : presented_)
                if (k.empty() || pk == k || (pk.size() > k.size() && pk.compare(0, k.size(), k) == 0 && pk[k.size()] == '/'))
                    dirs.insert(pk);
        }
    }
    if (all) {
        std::lock_guard<std::mutex> g(pres_mu_);
        for (auto& [pk, p] : presented_) dirs.insert(pk);
    }
    size_t n = 0;
    for (auto& k : dirs) {
        if (++n > 64) break;   // a storm: the rest refresh on Windows' next look (caches are already dropped)
        rescan(k, actions, filters);
    }
    for (auto& p : modified) {
        if (auto w = mac_path_to_windows(p)) {
            actions.emplace_back(*w, FILE_ACTION_MODIFIED);
            filters.push_back(FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
        }
    }
    if (actions.empty()) return;

    std::vector<uint8_t> buf(64 * 1024);
    size_t i = 0;
    while (i < actions.size()) {
        ULONG used = 0;
        size_t start = i;
        for (; i < actions.size(); ++i) {
            union {
                UINT8 b[sizeof(FSP_FSCTL_NOTIFY_INFO) + 2048 * sizeof(WCHAR)];
                FSP_FSCTL_NOTIFY_INFO n;
            } u;
            const auto& name = actions[i].first;
            if (name.size() > 2048) continue;
            u.n.Size = static_cast<UINT16>(sizeof(FSP_FSCTL_NOTIFY_INFO) + name.size() * sizeof(WCHAR));
            u.n.Filter = filters[i];
            u.n.Action = actions[i].second;
            std::memcpy(u.n.FileNameBuf, name.data(), name.size() * sizeof(WCHAR));
            if (!FspFileSystemAddNotifyInfo(&u.n, buf.data(), static_cast<ULONG>(buf.size()), &used)) break;
        }
        if (i == start) ++i;   // a single entry larger than the buffer: skip it
        if (!used) continue;
        // NotifyBegin waits for renames in progress; retry briefly, then give up (the caches are already dropped).
        NTSTATUS st = STATUS_CANT_WAIT;
        for (int t = 0; t < 20 && st == STATUS_CANT_WAIT; ++t) {
            st = FspFileSystemNotifyBegin(fs, 100);
            if (st == STATUS_CANT_WAIT) Sleep(10);
        }
        if (!NT_SUCCESS(st)) return;
        FspFileSystemNotify(fs, reinterpret_cast<FSP_FSCTL_NOTIFY_INFO*>(buf.data()), used);
        FspFileSystemNotifyEnd(fs);
        std::lock_guard<std::mutex> g(st_mu_);
        st_.notifications += 1;
    }
}

}  // namespace wsm::macfs
