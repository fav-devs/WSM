#pragma once
// FUSE kernel wire protocol (Linux fuse.h, protocol 7.x subset) as spoken by virtio-fs clients.
// All fields little-endian; the structs are packed by construction (explicit padding).
#include <cstdint>

namespace wsm::virtiofs::fuse {

enum Opcode : uint32_t {
    LOOKUP = 1, FORGET = 2, GETATTR = 3, SETATTR = 4, READLINK = 5, SYMLINK = 6, MKNOD = 8, MKDIR = 9,
    UNLINK = 10, RMDIR = 11, RENAME = 12, LINK = 13, OPEN = 14, READ = 15, WRITE = 16, STATFS = 17,
    RELEASE = 18, FSYNC = 20, SETXATTR = 21, GETXATTR = 22, LISTXATTR = 23, REMOVEXATTR = 24, FLUSH = 25,
    INIT = 26, OPENDIR = 27, READDIR = 28, RELEASEDIR = 29, FSYNCDIR = 30, GETLK = 31, SETLK = 32,
    SETLKW = 33, ACCESS = 34, CREATE = 35, INTERRUPT = 36, BMAP = 37, DESTROY = 38, IOCTL = 39, POLL = 40,
    NOTIFY_REPLY = 41, BATCH_FORGET = 42, FALLOCATE = 43, READDIRPLUS = 44, RENAME2 = 45, LSEEK = 46,
};

// Linux errno values: what the FUSE wire carries (negated in fuse_out_header.error).
enum Errno : int { E_PERM = 1, E_NOENT = 2, E_IO = 5, E_BADF = 9, E_ACCES = 13, E_EXIST = 17, E_NOTDIR = 20,
                   E_ISDIR = 21, E_INVAL = 22, E_NOSPC = 28, E_ROFS = 30, E_NOSYS = 38, E_NOTEMPTY = 39 };

enum : uint32_t { FATTR_MODE = 1, FATTR_UID = 2, FATTR_GID = 4, FATTR_SIZE = 8, FATTR_ATIME = 16, FATTR_MTIME = 32,
                  FATTR_FH = 64, FATTR_ATIME_NOW = 128, FATTR_MTIME_NOW = 256 };
enum : uint32_t { INIT_ASYNC_READ = 1u << 0, INIT_BIG_WRITES = 1u << 5, INIT_AUTO_INVAL_DATA = 1u << 12,
                  INIT_DO_READDIRPLUS = 1u << 13, INIT_READDIRPLUS_AUTO = 1u << 14 };
enum : uint32_t { S_IFDIR_ = 0040000, S_IFREG_ = 0100000 };

#pragma pack(push, 1)
struct InHeader { uint32_t len, opcode; uint64_t unique, nodeid; uint32_t uid, gid, pid; uint16_t total_extlen, padding; };
struct OutHeader { uint32_t len; int32_t error; uint64_t unique; };
struct InitIn { uint32_t major, minor, max_readahead, flags; };
struct InitOut { uint32_t major, minor, max_readahead, flags; uint16_t max_background, congestion_threshold;
                 uint32_t max_write, time_gran; uint16_t max_pages, map_alignment; uint32_t flags2, unused[7]; };
struct Attr { uint64_t ino, size, blocks, atime, mtime, ctime; uint32_t atimensec, mtimensec, ctimensec, mode, nlink,
              uid, gid, rdev, blksize, flags; };
struct EntryOut { uint64_t nodeid, generation, entry_valid, attr_valid; uint32_t entry_valid_nsec, attr_valid_nsec; Attr attr; };
struct AttrOut { uint64_t attr_valid; uint32_t attr_valid_nsec, dummy; Attr attr; };
struct GetattrIn { uint32_t getattr_flags, dummy; uint64_t fh; };
struct SetattrIn { uint32_t valid, padding; uint64_t fh, size, lock_owner, atime, mtime, ctime;
                   uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5; };
struct OpenIn { uint32_t flags, open_flags; };
struct OpenOut { uint64_t fh; uint32_t open_flags, padding; };
struct CreateIn { uint32_t flags, mode, umask, open_flags; };
struct MkdirIn { uint32_t mode, umask; };
struct ReadIn { uint64_t fh, offset; uint32_t size, read_flags; uint64_t lock_owner; uint32_t flags, padding; };
struct WriteIn { uint64_t fh, offset; uint32_t size, write_flags; uint64_t lock_owner; uint32_t flags, padding; };
struct WriteOut { uint32_t size, padding; };
struct ReleaseIn { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; };
struct FsyncIn { uint64_t fh; uint32_t fsync_flags, padding; };
struct RenameIn { uint64_t newdir; };
struct Rename2In { uint64_t newdir; uint32_t flags, padding; };
struct ForgetIn { uint64_t nlookup; };
struct BatchForgetIn { uint32_t count, dummy; };
struct ForgetOne { uint64_t nodeid, nlookup; };
struct Dirent { uint64_t ino, off; uint32_t namelen, type; };   // name follows, padded to 8 bytes
struct Kstatfs { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, padding, spare[6]; };
#pragma pack(pop)
static_assert(sizeof(InHeader) == 40 && sizeof(OutHeader) == 16 && sizeof(Attr) == 88 && sizeof(EntryOut) == 128 &&
              sizeof(AttrOut) == 104 && sizeof(InitOut) == 64 && sizeof(SetattrIn) == 88 && sizeof(Kstatfs) == 80 &&
              sizeof(ReadIn) == 40 && sizeof(WriteIn) == 40, "FUSE ABI layout");

}  // namespace wsm::virtiofs::fuse
