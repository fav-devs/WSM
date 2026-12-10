/*
 * wsmfs_fuse.h - FUSE kernel wire protocol (Linux fuse.h 7.x subset) in plain C, for the guest client.
 * Layouts are byte-identical to src/wsm-virtiofs/include/wsm/fuse_abi.hpp (the Windows server); the
 * _Static_asserts at the bottom pin the sizes. Little endian. Errors on the wire are NEGATED LINUX errno values.
 */
#ifndef WSMFS_FUSE_H
#define WSMFS_FUSE_H
#include <stdint.h>

#define FUSE_KERNEL_VERSION        7
#define FUSE_KERNEL_MINOR_WANTED   36
#define FUSE_ROOT_ID               1ULL

enum fuse_opcode {
	FUSE_LOOKUP = 1, FUSE_FORGET = 2, FUSE_GETATTR = 3, FUSE_SETATTR = 4, FUSE_READLINK = 5, FUSE_SYMLINK = 6,
	FUSE_MKNOD = 8, FUSE_MKDIR = 9, FUSE_UNLINK = 10, FUSE_RMDIR = 11, FUSE_RENAME = 12, FUSE_LINK = 13,
	FUSE_OPEN = 14, FUSE_READ = 15, FUSE_WRITE = 16, FUSE_STATFS = 17, FUSE_RELEASE = 18, FUSE_FSYNC = 20,
	FUSE_SETXATTR = 21, FUSE_GETXATTR = 22, FUSE_LISTXATTR = 23, FUSE_REMOVEXATTR = 24, FUSE_FLUSH = 25,
	FUSE_INIT = 26, FUSE_OPENDIR = 27, FUSE_READDIR = 28, FUSE_RELEASEDIR = 29, FUSE_FSYNCDIR = 30,
	FUSE_ACCESS = 34, FUSE_CREATE = 35, FUSE_INTERRUPT = 36, FUSE_DESTROY = 38, FUSE_BATCH_FORGET = 42,
	FUSE_READDIRPLUS = 44, FUSE_RENAME2 = 45,
};

/* FUSE_INIT flags */
#define FUSE_ASYNC_READ          (1u << 0)
#define FUSE_BIG_WRITES          (1u << 5)
#define FUSE_AUTO_INVAL_DATA     (1u << 12)
#define FUSE_DO_READDIRPLUS      (1u << 13)
#define FUSE_READDIRPLUS_AUTO    (1u << 14)
#define FUSE_MAX_PAGES           (1u << 22)

/* FUSE_SETATTR valid bits */
#define FATTR_MODE       (1u << 0)
#define FATTR_UID        (1u << 1)
#define FATTR_GID        (1u << 2)
#define FATTR_SIZE       (1u << 3)
#define FATTR_ATIME      (1u << 4)
#define FATTR_MTIME      (1u << 5)
#define FATTR_FH         (1u << 6)
#define FATTR_ATIME_NOW  (1u << 7)
#define FATTR_MTIME_NOW  (1u << 8)

/* Linux file-type bits in fuse_attr.mode (same values as Darwin's S_IF*) */
#define FUSE_S_IFMT   0170000u
#define FUSE_S_IFDIR  0040000u
#define FUSE_S_IFREG  0100000u
#define FUSE_S_IFLNK  0120000u

/* Linux open flags (FUSE_OPEN.flags) */
#define FUSE_O_RDONLY 0u
#define FUSE_O_WRONLY 1u
#define FUSE_O_RDWR   2u

#pragma pack(push, 1)
struct fuse_in_header  { uint32_t len, opcode; uint64_t unique, nodeid; uint32_t uid, gid, pid; uint16_t total_extlen, padding; };
struct fuse_out_header { uint32_t len; int32_t error; uint64_t unique; };
struct fuse_init_in    { uint32_t major, minor, max_readahead, flags; };
struct fuse_init_out   { uint32_t major, minor, max_readahead, flags; uint16_t max_background, congestion_threshold;
                         uint32_t max_write, time_gran; uint16_t max_pages, map_alignment; uint32_t flags2, unused[7]; };
struct fuse_attr       { uint64_t ino, size, blocks, atime, mtime, ctime; uint32_t atimensec, mtimensec, ctimensec, mode,
                         nlink, uid, gid, rdev, blksize, flags; };
struct fuse_entry_out  { uint64_t nodeid, generation, entry_valid, attr_valid; uint32_t entry_valid_nsec, attr_valid_nsec;
                         struct fuse_attr attr; };
struct fuse_attr_out   { uint64_t attr_valid; uint32_t attr_valid_nsec, dummy; struct fuse_attr attr; };
struct fuse_getattr_in { uint32_t getattr_flags, dummy; uint64_t fh; };
struct fuse_setattr_in { uint32_t valid, padding; uint64_t fh, size, lock_owner, atime, mtime, ctime;
                         uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5; };
struct fuse_open_in    { uint32_t flags, open_flags; };
struct fuse_open_out   { uint64_t fh; uint32_t open_flags, padding; };
struct fuse_create_in  { uint32_t flags, mode, umask, open_flags; };
struct fuse_mkdir_in   { uint32_t mode, umask; };
struct fuse_read_in    { uint64_t fh, offset; uint32_t size, read_flags; uint64_t lock_owner; uint32_t flags, padding; };
struct fuse_write_in   { uint64_t fh, offset; uint32_t size, write_flags; uint64_t lock_owner; uint32_t flags, padding; };
struct fuse_write_out  { uint32_t size, padding; };
struct fuse_release_in { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; };
struct fuse_flush_in   { uint64_t fh; uint32_t unused, padding; uint64_t lock_owner; };
struct fuse_fsync_in   { uint64_t fh; uint32_t fsync_flags, padding; };
struct fuse_rename_in  { uint64_t newdir; };
struct fuse_forget_in  { uint64_t nlookup; };
struct fuse_batch_forget_in { uint32_t count, dummy; };
struct fuse_forget_one { uint64_t nodeid, nlookup; };
struct fuse_dirent     { uint64_t ino, off; uint32_t namelen, type; /* name[namelen], padded to 8 */ };
struct fuse_kstatfs    { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, padding, spare[6]; };
struct fuse_statfs_out { struct fuse_kstatfs st; };
#pragma pack(pop)

_Static_assert(sizeof(struct fuse_in_header) == 40, "fuse_in_header");
_Static_assert(sizeof(struct fuse_out_header) == 16, "fuse_out_header");
_Static_assert(sizeof(struct fuse_attr) == 88, "fuse_attr");
_Static_assert(sizeof(struct fuse_entry_out) == 128, "fuse_entry_out");
_Static_assert(sizeof(struct fuse_attr_out) == 104, "fuse_attr_out");
_Static_assert(sizeof(struct fuse_init_out) == 64, "fuse_init_out");
_Static_assert(sizeof(struct fuse_setattr_in) == 88, "fuse_setattr_in");
_Static_assert(sizeof(struct fuse_kstatfs) == 80, "fuse_kstatfs");
_Static_assert(sizeof(struct fuse_read_in) == 40, "fuse_read_in");
_Static_assert(sizeof(struct fuse_write_in) == 40, "fuse_write_in");
_Static_assert(sizeof(struct fuse_dirent) == 24, "fuse_dirent");

#define FUSE_DIRENT_ALIGN(x)   (((x) + 7u) & ~7u)
#define FUSE_NAME_MAX          255u

#endif /* WSMFS_FUSE_H */
