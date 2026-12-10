#pragma once
// Mapping between the Mac's POSIX view (FUSE attributes, Linux errno) and what a Windows file system reports
// (NTSTATUS, FILETIME, FILE_ATTRIBUTE_*). Portable: plain numbers, no Windows headers, so it is tested on Linux and
// shared by the WinFsp layer.
#include <cstdint>
#include <string_view>

#include "wsm/macfs/fuse_client.hpp"

namespace wsm::macfs {

namespace nt {
// NTSTATUS values used by the file system (from ntstatus.h).
constexpr uint32_t S_SUCCESS = 0x00000000, S_BUFFER_OVERFLOW = 0x80000005, S_NO_MORE_FILES = 0x80000006,
                   S_NOT_IMPLEMENTED = 0xC0000002, S_INVALID_HANDLE = 0xC0000008, S_INVALID_PARAMETER = 0xC000000D,
                   S_ACCESS_DENIED = 0xC0000022, S_OBJECT_NAME_INVALID = 0xC0000033, S_OBJECT_NAME_NOT_FOUND = 0xC0000034,
                   S_OBJECT_NAME_COLLISION = 0xC0000035, S_OBJECT_PATH_NOT_FOUND = 0xC000003A,
                   S_SHARING_VIOLATION = 0xC0000043, S_QUOTA_EXCEEDED = 0xC0000044, S_NO_EAS_ON_FILE = 0xC0000052,
                   S_DISK_FULL = 0xC000007F, S_FILE_INVALID = 0xC0000098, S_INSUFFICIENT_RESOURCES = 0xC000009A,
                   S_DEVICE_NOT_CONNECTED = 0xC000009D, S_MEDIA_WRITE_PROTECTED = 0xC00000A2,
                   S_IO_TIMEOUT = 0xC00000B5, S_FILE_IS_A_DIRECTORY = 0xC00000BA, S_NOT_SUPPORTED = 0xC00000BB,
                   S_NOT_SAME_DEVICE = 0xC00000D4, S_DIRECTORY_NOT_EMPTY = 0xC0000101, S_NOT_A_DIRECTORY = 0xC0000103,
                   S_CANCELLED = 0xC0000120, S_IO_DEVICE_ERROR = 0xC0000185, S_RETRY = 0xC000022D,
                   S_TOO_MANY_LINKS = 0xC0000265, S_REPARSE_POINT_NOT_RESOLVED = 0xC0000280,
                   S_NOT_A_REPARSE_POINT = 0xC0000275, S_FILE_TOO_LARGE = 0xC0000904;
}  // namespace nt

namespace fa {
// FILE_ATTRIBUTE_* (winnt.h)
constexpr uint32_t A_READONLY = 0x1, A_HIDDEN = 0x2, A_SYSTEM = 0x4, A_DIRECTORY = 0x10, A_ARCHIVE = 0x20, A_NORMAL = 0x80,
                   A_REPARSE_POINT = 0x400;
}  // namespace fa

// A negative Linux errno (as the client returns it; 0 = success) -> NTSTATUS.
// not_found_is_path: the error came from resolving a parent ("a\b\c" with "a\b" missing) -> OBJECT_PATH_NOT_FOUND.
uint32_t errno_to_ntstatus(int neg_errno, bool not_found_is_path = false);

// Unix nanoseconds <-> FILETIME (100 ns ticks since 1601-01-01). 0 FILETIME means "not set" in Windows calls.
uint64_t unix_ns_to_filetime(int64_t ns);
int64_t filetime_to_unix_ns(uint64_t ft);

struct AttrPolicy {
    bool hide_dotfiles = true;    // ".bashrc" gets FILE_ATTRIBUTE_HIDDEN (as Finder hides it)
    bool read_only = false;       // the whole volume is read-only
};

// FILE_ATTRIBUTE_* for a Mac object called name (leaf, UTF-8). link_is_dir: for a symlink, whether its target is a
// directory (Windows distinguishes file and directory symbolic links).
uint32_t windows_attributes(const Attr& a, std::string_view name, const AttrPolicy& p, bool link_is_dir = false);

// Mode bits after the user changed FILE_ATTRIBUTE_READONLY: read-only clears every write bit, clearing it restores
// the owner's write bit (group/other stay as the Mac had them).
uint32_t mode_for_readonly(uint32_t mode, bool read_only);

// Allocation size Windows shows (rounded up to the block size).
uint64_t allocation_size(const Attr& a, uint32_t block = 4096);

// Linux open flags for a Windows access mask (GENERIC_* already mapped to FILE_* by the I/O manager).
uint32_t lx_open_flags(uint32_t granted_access, bool is_dir);

// Windows-style glob as ReadDirectory's pattern ('*' and '?', case-insensitive; DOS wildcards '<' '>' '"' treated
// like '*' '?' '.'). Works on UTF-16.
bool name_matches(std::u16string_view pattern, std::u16string_view name);

// Symbolic links. A Mac link target is a POSIX path; Windows wants a reparse target relative to the link's folder or
// absolute on this volume. rel_target: the Mac target translated to a Windows relative path ("..\x\y") or, for an
// absolute target inside an export, "\Export\x\y". Returns false if the target cannot be shown from Windows (leaves
// the exports, invalid name): the link is then shown as a reparse point Windows cannot follow.
//   link_path:  Mac client path of the link ("Home/a/link")
//   target:     what readlink returned ("../b" or "/Users/x/b")
//   export_roots: pairs of (client export name, absolute Mac path) to translate absolute targets
struct ExportRoot { std::string name, mac_path; };
bool link_target_to_windows(const std::string& link_path, const std::string& target, const ExportRoot* roots,
                            size_t nroots, std::u16string& out, bool& absolute);
// The reverse, for links created from Windows (mklink): a Windows target relative to the link or "\Export\..."
// absolute on this volume -> a Mac target (relative stays relative; absolute is resolved through the export roots).
bool windows_target_to_mac(const std::string& link_path, std::u16string_view target, const ExportRoot* roots,
                           size_t nroots, std::string& out);

}  // namespace wsm::macfs
