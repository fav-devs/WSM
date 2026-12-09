/* wsmfs_mount_args.h - mount(2) data for file-system type "wsmfs" (shared by the kext and mount_wsmfs). */
#ifndef WSMFS_MOUNT_ARGS_H
#define WSMFS_MOUNT_ARGS_H
#include <stdint.h>

#define WSMFS_ARGS_MAGIC    0x574d5341u   /* 'ASMW' */
#define WSMFS_ARGS_VERSION  1u

#define WSMFS_MNT_FAKE      0x1u          /* self-test build only: mount the in-memory fake host */
#define WSMFS_MNT_NOXATTR   0x2u          /* obsolete: no-xattr is the default now */
#define WSMFS_MNT_XATTR     0x4u          /* keep xattrs in AppleDouble "._" files on the host (VFS fallback) */

struct wsmfs_mount_args {
	uint32_t magic;          /* WSMFS_ARGS_MAGIC */
	uint32_t version;        /* WSMFS_ARGS_VERSION */
	uint32_t flags;          /* WSMFS_MNT_* */
	uint32_t uid, gid;       /* owner shown for every file (the host has no Unix owners) */
	int32_t  attr_ttl_ms;    /* -1: use the host's entry/attr validity; >= 0: override for this mount */
	uint32_t reserved[6];
};

/* Passing NULL data to mount(2) is allowed: owner = the mounting credential, host TTLs, real device. */
#endif
