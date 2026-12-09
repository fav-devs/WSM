/*
 * WsmFs.c - minimal read-only macOS VFS kext ("wsmfs"), de-risking experiment 1
 * for the native macOS file-system client (docs/handoff-native-fs-kext.md, section 6).
 *
 * What it does: registers a file-system type "wsmfs" with vfs_fsadd(). Each mount
 * shows a fixed in-memory tree:
 *
 *     /            (directory, fileid 2)
 *     /hello.txt   (regular file, fileid 3, contents "hello from wsmfs\n")
 *
 * Mount once loaded:   mount_wsmfs none /some/dir     (helper in mount_wsmfs.c), or
 *                      mount -t wsmfs none /some/dir  (needs mount_wsmfs in /sbin or
 *                      /System/Library/Filesystems/wsmfs.fs/Contents/Resources)
 *
 * Design (deliberately boring):
 *  - Per mount, one struct wsmfs_mount holding two node slots (root, hello.txt).
 *    Each slot caches at most one vnode pointer + its vid. Lookups re-validate the
 *    cached vnode with vnode_getwithvid(); vnop_reclaim clears the slot.
 *  - One lck_mtx per mount protects the slots. The mutex is never held across a
 *    call into VFS (vnode_create / vnode_getwithvid). A slot being created is
 *    marked busy; other threads msleep() on it until creation finishes.
 *  - Everything is read-only; write paths return EROFS.
 *  - Logging: kernel printf (shows up in `log show --predicate 'sender == "WsmFs"'`
 *    and in dmesg).
 *
 * KPIs used (all from Kernel.framework; the link-time check in build.sh confirms which
 * kext libraries export them):
 *   VFS registration : vfs_fsadd, vfs_fsremove, vn_default_error, vnop_*_desc
 *   mount_t          : vfs_setfsprivate, vfs_fsprivate, vfs_setflags, vfs_flags,
 *                      vfs_statfs, vfs_getnewfsid, vflush
 *   vnode_t          : vnode_create (name cache entry for hello.txt is added by
 *                      vnode_create via vnfs_cnp), vnode_getwithvid, vnode_get,
 *                      vnode_vid, vnode_fsnode, vnode_clearfsnode, vnode_vtype
 *   uio              : uio_resid, uio_offset, uio_setoffset, uiomove
 *   locking/sleep    : lck_grp_alloc_init, lck_grp_free, lck_mtx_alloc_init,
 *                      lck_mtx_free, lck_mtx_lock, lck_mtx_unlock, msleep, wakeup
 *   memory           : OSMalloc_Tagalloc, OSMalloc_Tagfree, OSMalloc, OSFree
 *   misc             : nanotime, printf, bzero, bcopy, strlcpy, strlen, bcmp
 *   kmod glue        : _start/_stop from libkmod.a (calls _realmain/_antimain)
 *
 * Verified on macOS 26.7.3 x86_64 (kmutil libraries against the boot KC): all 51
 * imports resolve to com.apple.kpi.bsd / com.apple.kpi.libkern; none needs
 * com.apple.kpi.private.
 */

#include <mach/mach_types.h>
#include <mach/kmod.h>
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
#include <string.h>
#include <kern/locks.h>
#include <libkern/OSMalloc.h>
#include <libkern/libkern.h>

#define WSMFS_NAME          "wsmfs"
#define WSMFS_BUNDLE_ID     "com.wsm.kext.WsmFs"
#define WSMFS_LOG(fmt, ...) printf("WsmFs: " fmt "\n", ##__VA_ARGS__)

/* Node indices / identities of the fixed tree. */
#define WSMFS_NODE_ROOT     0
#define WSMFS_NODE_HELLO    1
#define WSMFS_NODE_COUNT    2

#define WSMFS_ROOT_PARENTID 1ULL
#define WSMFS_ROOT_FILEID   2ULL
#define WSMFS_HELLO_FILEID  3ULL

static const char wsmfs_hello_name[] = "hello.txt";
static const char wsmfs_hello_data[] = "hello from wsmfs\n";
#define WSMFS_HELLO_NAMELEN ((int)(sizeof(wsmfs_hello_name) - 1))
#define WSMFS_HELLO_SIZE    ((off_t)(sizeof(wsmfs_hello_data) - 1))

/*
 * VNOP_READDIR without VNODE_READDIR_EXTENDED must return the legacy "struct dirent"
 * (32-bit d_ino). In KERNEL builds __DARWIN_64_BIT_INO_T is 0, so <sys/dirent.h>
 * gives exactly that layout. Fail the build if that ever changes.
 */
_Static_assert(sizeof(((struct dirent *)0)->d_ino) == 4,
    "expected legacy struct dirent (32-bit d_ino) in kernel headers");

struct wsmfs_mount;

struct wsmfs_node {
	struct wsmfs_mount *wm;     /* back pointer, constant */
	uint32_t            idx;    /* WSMFS_NODE_*, constant */
	/* The fields below are protected by wm->mtx. */
	vnode_t             vp;     /* cached vnode or NULLVP */
	uint32_t            vid;    /* vnode_vid(vp) when cached */
	int                 busy;   /* vnode_create in progress */
};

struct wsmfs_mount {
	mount_t             mp;
	lck_mtx_t          *mtx;
	uint32_t            fsid;
	struct timespec     mount_time;
	struct wsmfs_node   nodes[WSMFS_NODE_COUNT];
};

/* Globals, set in start, cleared in stop. */
static OSMallocTag      g_tag = NULL;
static lck_grp_t       *g_lck_grp = NULL;
static vfstable_t       g_vfstable = NULL;

static int (**wsmfs_vnodeop_p)(void *) = NULL;

/* ------------------------------------------------------------------------- */
/* Node / vnode helpers                                                       */
/* ------------------------------------------------------------------------- */

static struct wsmfs_node *
wsmfs_vnode_node(vnode_t vp)
{
	return (struct wsmfs_node *)vnode_fsnode(vp);
}

/*
 * Return the vnode for node `idx` with an iocount held (caller must vnode_put()).
 * dvp/cnp are optional (used for the name cache / identity of hello.txt).
 */
static int
wsmfs_get_vnode(struct wsmfs_mount *wm, uint32_t idx, vnode_t dvp,
    struct componentname *cnp, vnode_t *vpp)
{
	struct wsmfs_node *n;
	struct vnode_fsparam param;
	vnode_t vp;
	uint32_t vid;
	int err;

	*vpp = NULLVP;
	if (wm == NULL || idx >= WSMFS_NODE_COUNT) {
		return EINVAL;
	}
	n = &wm->nodes[idx];

	for (;;) {
		lck_mtx_lock(wm->mtx);

		if (n->busy) {
			/* Another thread is creating this vnode; wait for it. */
			(void)msleep(n, wm->mtx, PINOD, "wsmfs_vbusy", NULL);
			lck_mtx_unlock(wm->mtx);
			continue;
		}

		if (n->vp != NULLVP) {
			vp = n->vp;
			vid = n->vid;
			lck_mtx_unlock(wm->mtx);

			err = vnode_getwithvid(vp, vid);
			if (err == 0) {
				*vpp = vp;
				return 0;
			}

			/*
			 * The cached vnode is being reclaimed (or was recycled). Wait for
			 * vnop_reclaim to clear the slot, with a timeout so we never hang
			 * if we miss the wakeup.
			 */
			lck_mtx_lock(wm->mtx);
			if (n->vp == vp && n->vid == vid) {
				struct timespec ts = { 0, 10 * 1000 * 1000 }; /* 10 ms */
				(void)msleep(n, wm->mtx, PINOD, "wsmfs_vrcl", &ts);
			}
			lck_mtx_unlock(wm->mtx);
			continue;
		}

		/* No vnode yet: create one. */
		n->busy = 1;
		lck_mtx_unlock(wm->mtx);
		break;
	}

	bzero(&param, sizeof(param));
	param.vnfs_mp = wm->mp;
	param.vnfs_str = WSMFS_NAME;
	param.vnfs_fsnode = n;
	param.vnfs_vops = wsmfs_vnodeop_p;
	param.vnfs_marksystem = 0;
	param.vnfs_rdev = 0;
	if (idx == WSMFS_NODE_ROOT) {
		param.vnfs_vtype = VDIR;
		param.vnfs_dvp = NULLVP;
		param.vnfs_markroot = 1;
		param.vnfs_filesize = 0;
		param.vnfs_cnp = NULL;
		param.vnfs_flags = VNFS_NOCACHE | VNFS_CANTCACHE;
	} else {
		param.vnfs_vtype = VREG;
		param.vnfs_dvp = dvp;
		param.vnfs_markroot = 0;
		param.vnfs_filesize = WSMFS_HELLO_SIZE;
		if (dvp != NULLVP && cnp != NULL) {
			param.vnfs_cnp = cnp;
			param.vnfs_flags = (cnp->cn_flags & MAKEENTRY) ? 0 : VNFS_NOCACHE;
		} else {
			param.vnfs_cnp = NULL;
			param.vnfs_flags = VNFS_NOCACHE;
		}
	}

	vp = NULLVP;
	err = vnode_create(VNCREATE_FLAVOR, (uint32_t)sizeof(param), &param, &vp);

	lck_mtx_lock(wm->mtx);
	n->busy = 0;
	if (err == 0 && vp != NULLVP) {
		n->vp = vp;
		n->vid = vnode_vid(vp);
	}
	wakeup(n);
	lck_mtx_unlock(wm->mtx);

	if (err != 0) {
		WSMFS_LOG("vnode_create(node %u) failed: %d", idx, err);
		return err;
	}
	if (vp == NULLVP) {
		WSMFS_LOG("vnode_create(node %u) returned no vnode", idx);
		return EIO;
	}
	*vpp = vp;
	return 0;
}

/* ------------------------------------------------------------------------- */
/* VFS operations                                                             */
/* ------------------------------------------------------------------------- */

static void
wsmfs_free_mount(struct wsmfs_mount *wm)
{
	if (wm == NULL) {
		return;
	}
	if (wm->mtx != NULL) {
		lck_mtx_free(wm->mtx, g_lck_grp);
		wm->mtx = NULL;
	}
	OSFree(wm, (uint32_t)sizeof(*wm), g_tag);
}

static int
wsmfs_vfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	struct wsmfs_mount *wm;
	struct vfsstatfs *sfs;
	uint32_t i;

	(void)devvp;
	(void)data;
	(void)ctx;

	if (vfs_flags(mp) & MNT_UPDATE) {
		/* Nothing can be changed on this read-only toy. */
		return ENOTSUP;
	}

	wm = (struct wsmfs_mount *)OSMalloc((uint32_t)sizeof(*wm), g_tag);
	if (wm == NULL) {
		return ENOMEM;
	}
	bzero(wm, sizeof(*wm));

	wm->mtx = lck_mtx_alloc_init(g_lck_grp, LCK_ATTR_NULL);
	if (wm->mtx == NULL) {
		wsmfs_free_mount(wm);
		return ENOMEM;
	}
	wm->mp = mp;
	nanotime(&wm->mount_time);
	for (i = 0; i < WSMFS_NODE_COUNT; i++) {
		wm->nodes[i].wm = wm;
		wm->nodes[i].idx = i;
		wm->nodes[i].vp = NULLVP;
		wm->nodes[i].vid = 0;
		wm->nodes[i].busy = 0;
	}

	vfs_getnewfsid(mp);
	sfs = vfs_statfs(mp);
	wm->fsid = (uint32_t)sfs->f_fsid.val[0];
	(void)strlcpy(sfs->f_mntfromname, WSMFS_NAME, sizeof(sfs->f_mntfromname));

	vfs_setflags(mp, (uint64_t)(MNT_RDONLY | MNT_NOSUID | MNT_NODEV | MNT_LOCAL));
	vfs_setfsprivate(mp, wm);

	WSMFS_LOG("mounted on %s", sfs->f_mntonname);
	return 0;
}

static int
wsmfs_vfs_start(mount_t mp, int flags, vfs_context_t ctx)
{
	(void)mp;
	(void)flags;
	(void)ctx;
	return 0;
}

static int
wsmfs_vfs_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
	struct wsmfs_mount *wm;
	int flush_flags;
	int err;
	uint32_t i;

	(void)ctx;

	wm = (struct wsmfs_mount *)vfs_fsprivate(mp);
	if (wm == NULL) {
		return 0;
	}

	flush_flags = (mntflags & MNT_FORCE) ? FORCECLOSE : 0;
	err = vflush(mp, NULLVP, flush_flags);
	if (err != 0) {
		WSMFS_LOG("unmount: vflush failed: %d", err);
		return err;
	}

	/* Every vnode must be reclaimed now; never free state a live vnode points at. */
	lck_mtx_lock(wm->mtx);
	for (i = 0; i < WSMFS_NODE_COUNT; i++) {
		if (wm->nodes[i].vp != NULLVP || wm->nodes[i].busy) {
			lck_mtx_unlock(wm->mtx);
			WSMFS_LOG("unmount: node %u still has a vnode, refusing", i);
			return EBUSY;
		}
	}
	lck_mtx_unlock(wm->mtx);

	vfs_setfsprivate(mp, NULL);
	wsmfs_free_mount(wm);
	WSMFS_LOG("unmounted");
	return 0;
}

static int
wsmfs_vfs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
	struct wsmfs_mount *wm;

	(void)ctx;
	*vpp = NULLVP;
	wm = (struct wsmfs_mount *)vfs_fsprivate(mp);
	if (wm == NULL) {
		return EIO;
	}
	return wsmfs_get_vnode(wm, WSMFS_NODE_ROOT, NULLVP, NULL, vpp);
}

static int
wsmfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, vfs_context_t ctx)
{
	struct wsmfs_mount *wm;

	(void)ctx;
	wm = (struct wsmfs_mount *)vfs_fsprivate(mp);
	if (wm == NULL) {
		return EIO;
	}

	VFSATTR_RETURN(fsap, f_objcount, 2ULL);
	VFSATTR_RETURN(fsap, f_filecount, 1ULL);
	VFSATTR_RETURN(fsap, f_dircount, 1ULL);
	VFSATTR_RETURN(fsap, f_maxobjcount, 2ULL);
	VFSATTR_RETURN(fsap, f_bsize, 4096U);
	VFSATTR_RETURN(fsap, f_iosize, (size_t)4096);
	VFSATTR_RETURN(fsap, f_blocks, 1ULL);
	VFSATTR_RETURN(fsap, f_bfree, 0ULL);
	VFSATTR_RETURN(fsap, f_bavail, 0ULL);
	VFSATTR_RETURN(fsap, f_bused, 1ULL);
	VFSATTR_RETURN(fsap, f_files, 2ULL);
	VFSATTR_RETURN(fsap, f_ffree, 0ULL);
	VFSATTR_RETURN(fsap, f_create_time, wm->mount_time);
	VFSATTR_RETURN(fsap, f_modify_time, wm->mount_time);

	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *cap = &fsap->f_capabilities;

		bzero(cap, sizeof(*cap));
		cap->capabilities[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS;
		cap->valid[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS;
		cap->capabilities[VOL_CAPABILITIES_INTERFACES] = 0;
		cap->valid[VOL_CAPABILITIES_INTERFACES] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	return 0;
}

static int
wsmfs_vfs_sync(mount_t mp, int waitfor, vfs_context_t ctx)
{
	(void)mp;
	(void)waitfor;
	(void)ctx;
	return 0; /* read-only: nothing to write back */
}

/* ------------------------------------------------------------------------- */
/* Vnode operations                                                           */
/* ------------------------------------------------------------------------- */

static int
wsmfs_vnop_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct wsmfs_node *dn;
	vnode_t vp = NULLVP;
	int islast = (cnp->cn_flags & ISLASTCN) != 0;
	int err;

	*ap->a_vpp = NULLVP;

	if (vnode_vtype(dvp) != VDIR) {
		return ENOTDIR;
	}
	dn = wsmfs_vnode_node(dvp);
	if (dn == NULL || dn->idx != WSMFS_NODE_ROOT) {
		return ENOTDIR;
	}

	/* "." and ".." (root is the only directory, so both resolve to it). */
	if ((cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') ||
	    (cnp->cn_flags & ISDOTDOT) ||
	    (cnp->cn_namelen == 2 && cnp->cn_nameptr[0] == '.' && cnp->cn_nameptr[1] == '.')) {
		if (islast && cnp->cn_nameiop != LOOKUP) {
			return EROFS;
		}
		err = vnode_get(dvp);
		if (err != 0) {
			return err;
		}
		*ap->a_vpp = dvp;
		return 0;
	}

	if (cnp->cn_namelen == WSMFS_HELLO_NAMELEN &&
	    bcmp(cnp->cn_nameptr, wsmfs_hello_name, (size_t)WSMFS_HELLO_NAMELEN) == 0) {
		if (islast && (cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME)) {
			return EROFS;
		}
		err = wsmfs_get_vnode(dn->wm, WSMFS_NODE_HELLO, dvp, cnp, &vp);
		if (err != 0) {
			return err;
		}
		*ap->a_vpp = vp;
		return 0;
	}

	if (islast && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
		return EROFS;
	}
	return ENOENT;
}

static int
wsmfs_vnop_open(struct vnop_open_args *ap)
{
	enum vtype t = vnode_vtype(ap->a_vp);

	if (t != VREG && t != VDIR) {
		return ENOTSUP;
	}
	if (ap->a_mode & (FWRITE | O_TRUNC | O_APPEND)) {
		return EROFS;
	}
	return 0;
}

static int
wsmfs_vnop_close(struct vnop_close_args *ap)
{
	(void)ap;
	return 0;
}

static int
wsmfs_vnop_access(struct vnop_access_args *ap)
{
	if ((uint32_t)ap->a_action & (uint32_t)KAUTH_VNODE_WRITE_RIGHTS) {
		return EROFS;
	}
	return 0;
}

static int
wsmfs_vnop_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct wsmfs_node *n = wsmfs_vnode_node(vp);
	struct wsmfs_mount *wm;
	struct timespec ts;

	if (n == NULL) {
		return EIO;
	}
	wm = n->wm;
	ts = wm->mount_time;

	if (n->idx == WSMFS_NODE_ROOT) {
		VATTR_RETURN(vap, va_type, VDIR);
		VATTR_RETURN(vap, va_mode, (mode_t)(S_IFDIR | 0555));
		VATTR_RETURN(vap, va_nlink, 2ULL);
		VATTR_RETURN(vap, va_fileid, WSMFS_ROOT_FILEID);
		VATTR_RETURN(vap, va_parentid, WSMFS_ROOT_PARENTID);
		VATTR_RETURN(vap, va_data_size, 3ULL * 16ULL);
		VATTR_RETURN(vap, va_total_size, 3ULL * 16ULL);
		VATTR_RETURN(vap, va_data_alloc, 4096ULL);
		VATTR_RETURN(vap, va_total_alloc, 4096ULL);
	} else {
		VATTR_RETURN(vap, va_type, VREG);
		VATTR_RETURN(vap, va_mode, (mode_t)(S_IFREG | 0444));
		VATTR_RETURN(vap, va_nlink, 1ULL);
		VATTR_RETURN(vap, va_fileid, WSMFS_HELLO_FILEID);
		VATTR_RETURN(vap, va_parentid, WSMFS_ROOT_FILEID);
		VATTR_RETURN(vap, va_data_size, (uint64_t)WSMFS_HELLO_SIZE);
		VATTR_RETURN(vap, va_total_size, (uint64_t)WSMFS_HELLO_SIZE);
		VATTR_RETURN(vap, va_data_alloc, 4096ULL);
		VATTR_RETURN(vap, va_total_alloc, 4096ULL);
	}
	VATTR_RETURN(vap, va_uid, (uid_t)0);
	VATTR_RETURN(vap, va_gid, (gid_t)0);
	VATTR_RETURN(vap, va_flags, 0U);
	VATTR_RETURN(vap, va_iosize, 4096U);
	VATTR_RETURN(vap, va_fsid, wm->fsid);
	VATTR_RETURN(vap, va_filerev, 0ULL);
	VATTR_RETURN(vap, va_gen, 0U);
	VATTR_RETURN(vap, va_create_time, ts);
	VATTR_RETURN(vap, va_access_time, ts);
	VATTR_RETURN(vap, va_modify_time, ts);
	VATTR_RETURN(vap, va_change_time, ts);
	return 0;
}

static int
wsmfs_vnop_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct wsmfs_node *n = wsmfs_vnode_node(vp);
	off_t off;
	user_ssize_t resid;
	off_t avail;
	int len;

	if (n == NULL) {
		return EIO;
	}
	if (vnode_vtype(vp) == VDIR) {
		return EISDIR;
	}
	if (vnode_vtype(vp) != VREG || n->idx != WSMFS_NODE_HELLO) {
		return EPERM;
	}

	off = uio_offset(uio);
	resid = uio_resid(uio);
	if (off < 0) {
		return EINVAL;
	}
	if (resid <= 0 || off >= WSMFS_HELLO_SIZE) {
		return 0; /* EOF or nothing requested */
	}
	avail = WSMFS_HELLO_SIZE - off;
	len = (int)((resid < (user_ssize_t)avail) ? resid : (user_ssize_t)avail);
	return uiomove(&wsmfs_hello_data[off], len, uio);
}

/* One directory entry of the fixed root directory. */
struct wsmfs_dentry {
	const char *name;
	uint32_t    ino;
	uint8_t     type;
};

static const struct wsmfs_dentry wsmfs_root_entries[] = {
	{ ".",         (uint32_t)WSMFS_ROOT_FILEID,  DT_DIR },
	{ "..",        (uint32_t)WSMFS_ROOT_FILEID,  DT_DIR },
	{ "hello.txt", (uint32_t)WSMFS_HELLO_FILEID, DT_REG },
};
#define WSMFS_ROOT_NENTRIES ((off_t)(sizeof(wsmfs_root_entries) / sizeof(wsmfs_root_entries[0])))

/*
 * Directory offsets are entry indices (0, 1, 2, then EOF at 3); the VFS treats them
 * as opaque cookies and hands back whatever uio_offset we leave behind.
 */
static int
wsmfs_vnop_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct wsmfs_node *n = wsmfs_vnode_node(vp);
	struct dirent de;
	off_t idx;
	int count = 0;
	int err = 0;

	if (ap->a_eofflag != NULL) {
		*ap->a_eofflag = 0;
	}
	if (ap->a_numdirent != NULL) {
		*ap->a_numdirent = 0;
	}
	if (n == NULL) {
		return EIO;
	}
	if (vnode_vtype(vp) != VDIR || n->idx != WSMFS_NODE_ROOT) {
		return ENOTDIR;
	}
	/* We did not set VFS_TBLREADDIR_EXTENDED, so these must not be asked for. */
	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;
	}

	idx = uio_offset(uio);
	if (idx < 0) {
		return EINVAL;
	}

	while (idx < WSMFS_ROOT_NENTRIES) {
		const struct wsmfs_dentry *e = &wsmfs_root_entries[idx];
		size_t namlen = strlen(e->name);
		size_t reclen;

		/* header + name + NUL, rounded up to 4 bytes, never past the struct */
		reclen = __builtin_offsetof(struct dirent, d_name) + namlen + 1;
		reclen = (reclen + 3) & ~(size_t)3;
		if (namlen >= sizeof(de.d_name) || reclen > sizeof(de)) {
			err = ENAMETOOLONG;
			break;
		}
		if (uio_resid(uio) < (user_ssize_t)reclen) {
			break;
		}

		bzero(&de, sizeof(de));
		de.d_ino = e->ino;
		de.d_reclen = (__uint16_t)reclen;
		de.d_type = e->type;
		de.d_namlen = (__uint8_t)namlen;
		bcopy(e->name, de.d_name, namlen); /* NUL already there from bzero */

		err = uiomove((const char *)&de, (int)reclen, uio);
		if (err != 0) {
			break;
		}
		idx++;
		count++;
	}

	/* uiomove advanced the offset by bytes; replace it with our cookie. */
	uio_setoffset(uio, idx);

	if (err == 0 && count == 0 && idx < WSMFS_ROOT_NENTRIES) {
		err = EINVAL; /* buffer too small for even one entry */
	}
	if (ap->a_eofflag != NULL) {
		*ap->a_eofflag = (idx >= WSMFS_ROOT_NENTRIES) ? 1 : 0;
	}
	if (ap->a_numdirent != NULL) {
		*ap->a_numdirent = count;
	}
	return err;
}

static int
wsmfs_vnop_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 1;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = 255;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = 1024;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = 512;
		return 0;
	case _PC_CHOWN_RESTRICTED:
		*ap->a_retval = 200112;
		return 0;
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = 1;
		return 0;
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	default:
		return EINVAL;
	}
}

static int
wsmfs_vnop_inactive(struct vnop_inactive_args *ap)
{
	(void)ap;
	return 0; /* keep the vnode cached; reclaim does the cleanup */
}

static int
wsmfs_vnop_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = wsmfs_vnode_node(vp);

	if (n != NULL) {
		struct wsmfs_mount *wm = n->wm;

		lck_mtx_lock(wm->mtx);
		if (n->vp == vp) {
			n->vp = NULLVP;
			n->vid = 0;
		}
		wakeup(n);
		lck_mtx_unlock(wm->mtx);
	}
	vnode_clearfsnode(vp);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Registration tables                                                        */
/* ------------------------------------------------------------------------- */

#define WSMFS_VOP(f) ((int (*)(void *))(f))

static const struct vnodeopv_entry_desc wsmfs_vnodeop_entries[] = {
	{ &vnop_default_desc,  WSMFS_VOP(vn_default_error) },
	{ &vnop_lookup_desc,   WSMFS_VOP(wsmfs_vnop_lookup) },
	{ &vnop_open_desc,     WSMFS_VOP(wsmfs_vnop_open) },
	{ &vnop_close_desc,    WSMFS_VOP(wsmfs_vnop_close) },
	{ &vnop_access_desc,   WSMFS_VOP(wsmfs_vnop_access) },
	{ &vnop_getattr_desc,  WSMFS_VOP(wsmfs_vnop_getattr) },
	{ &vnop_read_desc,     WSMFS_VOP(wsmfs_vnop_read) },
	{ &vnop_readdir_desc,  WSMFS_VOP(wsmfs_vnop_readdir) },
	{ &vnop_pathconf_desc, WSMFS_VOP(wsmfs_vnop_pathconf) },
	{ &vnop_inactive_desc, WSMFS_VOP(wsmfs_vnop_inactive) },
	{ &vnop_reclaim_desc,  WSMFS_VOP(wsmfs_vnop_reclaim) },
	{ NULL, NULL }
};

static struct vnodeopv_desc wsmfs_vnodeopv_desc = {
	&wsmfs_vnodeop_p,
	wsmfs_vnodeop_entries
};

static struct vnodeopv_desc *wsmfs_vnodeopv_descs[] = {
	&wsmfs_vnodeopv_desc,
	NULL
};

static struct vfsops wsmfs_vfsops = {
	.vfs_mount   = wsmfs_vfs_mount,
	.vfs_start   = wsmfs_vfs_start,
	.vfs_unmount = wsmfs_vfs_unmount,
	.vfs_root    = wsmfs_vfs_root,
	.vfs_getattr = wsmfs_vfs_getattr,
	.vfs_sync    = wsmfs_vfs_sync,
	/* everything else NULL: the VFS_* wrappers return ENOTSUP for NULL slots */
};

/* ------------------------------------------------------------------------- */
/* kmod start / stop                                                          */
/* ------------------------------------------------------------------------- */

static void
wsmfs_free_globals(void)
{
	if (g_lck_grp != NULL) {
		lck_grp_free(g_lck_grp);
		g_lck_grp = NULL;
	}
	if (g_tag != NULL) {
		OSMalloc_Tagfree(g_tag);
		g_tag = NULL;
	}
}

kern_return_t WsmFs_start(kmod_info_t *ki, void *d);
kern_return_t WsmFs_stop(kmod_info_t *ki, void *d);

kern_return_t
WsmFs_start(kmod_info_t *ki, void *d)
{
	struct vfs_fsentry vfe;
	int err;

	(void)ki;
	(void)d;

	g_tag = OSMalloc_Tagalloc(WSMFS_BUNDLE_ID, OSMT_DEFAULT);
	if (g_tag == NULL) {
		WSMFS_LOG("OSMalloc_Tagalloc failed");
		return KERN_FAILURE;
	}
	g_lck_grp = lck_grp_alloc_init(WSMFS_BUNDLE_ID, LCK_GRP_ATTR_NULL);
	if (g_lck_grp == NULL) {
		WSMFS_LOG("lck_grp_alloc_init failed");
		wsmfs_free_globals();
		return KERN_FAILURE;
	}

	bzero(&vfe, sizeof(vfe));
	vfe.vfe_vfsops = &wsmfs_vfsops;
	vfe.vfe_vopcnt = 1;
	vfe.vfe_opvdescs = wsmfs_vnodeopv_descs;
	vfe.vfe_fstypenum = 0; /* ignored with VFS_TBLNOTYPENUM */
	(void)strlcpy(vfe.vfe_fsname, WSMFS_NAME, sizeof(vfe.vfe_fsname));
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM |
	    VFS_TBL64BITREADY | VFS_TBLLOCALVOL;
	vfe.vfe_reserv[0] = NULL;
	vfe.vfe_reserv[1] = NULL;

	err = vfs_fsadd(&vfe, &g_vfstable);
	if (err != 0) {
		WSMFS_LOG("vfs_fsadd failed: %d", err);
		g_vfstable = NULL;
		wsmfs_free_globals();
		return KERN_FAILURE;
	}

	WSMFS_LOG("registered file system \"%s\"", WSMFS_NAME);
	return KERN_SUCCESS;
}

kern_return_t
WsmFs_stop(kmod_info_t *ki, void *d)
{
	int err;

	(void)ki;
	(void)d;

	if (g_vfstable != NULL) {
		err = vfs_fsremove(g_vfstable);
		if (err != 0) {
			/* EBUSY while any wsmfs volume is mounted: refuse to unload. */
			WSMFS_LOG("vfs_fsremove failed: %d (still mounted?)", err);
			return KERN_FAILURE;
		}
		g_vfstable = NULL;
	}
	wsmfs_free_globals();
	WSMFS_LOG("unregistered");
	return KERN_SUCCESS;
}

/*
 * kmod glue, equivalent to what Xcode generates for a C kext: libkmod.a provides
 * _start/_stop, which call _realmain/_antimain.
 */
extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

KMOD_EXPLICIT_DECL(com.wsm.kext.WsmFs, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = WsmFs_start;
__private_extern__ kmod_stop_func_t *_antimain = WsmFs_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
