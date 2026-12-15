/*
 * wsmfs_kern.h - common kernel includes and helpers for the C parts of WsmFsClient.kext.
 */
#ifndef WSMFS_KERN_H
#define WSMFS_KERN_H

#include <mach/mach_types.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/dirent.h>
#include <sys/uio.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/time.h>
#include <sys/unistd.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/ubc.h>
#include <sys/xattr.h>
#include <string.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <libkern/OSMalloc.h>
#include <libkern/libkern.h>

#include "wsm_fs_proto.h"
#include "wsmfs_fuse.h"
#include "wsmfs_chan.h"

extern OSMallocTag wsmfs_tag;
extern lck_grp_t  *wsmfs_lck_grp;

static inline void *
wsmfs_zalloc(size_t n)
{
	void *p;
	if (n == 0 || n > 0xffffffffUL) {
		return NULL;
	}
	p = OSMalloc((uint32_t)n, wsmfs_tag);
	if (p != NULL) {
		bzero(p, n);
	}
	return p;
}

static inline void
wsmfs_free(void *p, size_t n)
{
	if (p != NULL) {
		OSFree(p, (uint32_t)n, wsmfs_tag);
	}
}

/* VFS registration (wsmfs_vfs.c) */
int  wsmfs_vfs_register(void);
int  wsmfs_vfs_unregister(void);

#if WSMFS_SELFTEST
/* In-memory fake host (wsmfs_fake.c): serves one FUSE request synchronously. Returns reply length (0 = no reply). */
size_t wsmfs_fake_handle(const uint8_t *req, size_t req_len, uint8_t *rsp, size_t rsp_cap);
void   wsmfs_fake_fini(void);
uint64_t wsmfs_fake_outstanding_lookups(void);
#endif

#endif /* WSMFS_KERN_H */
