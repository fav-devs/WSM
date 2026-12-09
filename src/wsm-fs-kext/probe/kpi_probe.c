/*
 * kpi_probe.c - link-only probe (never loaded): references the KPIs the real wsmfs
 * client will need so `kmutil libraries` can say which kext library exports each one.
 * Built by probe.sh into /tmp/wsmfs-build/probe on the guest.
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>
#include <sys/param.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/buf.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/kauth.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>

/* Not declared in Kernel.framework: probe whether the kernel exports them anyway. */
extern int vnode_pagein(void);
extern int vnode_pageout(void);


typedef void (*fp_t)(void);
#define P(f) ((fp_t)(f))

fp_t wsmfs_probe_bsd[] = {
	/* UBC / cluster I/O (big reads/writes through the page cache) */
	P(cluster_read), P(cluster_read_ext), P(cluster_write), P(cluster_write_ext),
	P(cluster_pagein), P(cluster_pagein_ext), P(cluster_pageout), P(cluster_pageout_ext),
	P(cluster_push), P(cluster_copy_ubc_data), P(cluster_copy_upl_data), P(cluster_zero),
	P(ubc_setsize), P(ubc_getsize), P(ubc_msync), P(ubc_create_upl), P(ubc_upl_map),
	P(ubc_upl_unmap), P(ubc_upl_commit_range), P(ubc_upl_abort_range),
	P(ubc_upl_pageinfo), P(ubc_pages_resident),
	/* buf KPIs (VNOP_STRATEGY path) */
	P(buf_alloc), P(buf_free), P(buf_setdataptr), P(buf_dataptr), P(buf_biodone),
	P(buf_map), P(buf_unmap), P(buf_setupl), P(buf_upl), P(buf_count), P(buf_blkno),
	P(buf_flags), P(buf_vnode), P(buf_seterror), P(buf_setresid), P(buf_strategy),
	/* name cache / identity / notifications */
	P(cache_enter), P(cache_lookup), P(cache_purge), P(cache_purge_negatives),
	P(vnode_update_identity), P(vnode_setnocache), P(vnode_notify), P(vnode_ismonitored),
	P(vfs_setauthcache_ttl), P(vfs_clearauthcache_ttl), P(vnode_uncache_credentials),
	P(vfs_setlocklocal), P(vfs_ioattr), P(vfs_setioattr), P(vnode_setmultipath),
	/* threads / timers / atomics for a ring driver */
	P(thread_call_allocate), P(thread_call_enter_delayed), P(thread_call_free),
	P(OSCompareAndSwap),
	/* not in the SDK headers: expected MISSING */
	P(vnode_pagein), P(vnode_pageout), P(vn_rdwr), /* vn_rdwr is declared */
};

kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);
static kern_return_t probe_start(kmod_info_t *ki, void *d) { (void)ki; (void)d; return KERN_FAILURE; }
static kern_return_t probe_stop(kmod_info_t *ki, void *d) { (void)ki; (void)d; return KERN_SUCCESS; }
KMOD_EXPLICIT_DECL(com.wsm.kext.WsmFsKpiProbe, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = probe_start;
__private_extern__ kmod_stop_func_t *_antimain = probe_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
