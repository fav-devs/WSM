/*
 * wsmfs_vfs.c - the "wsmfs" VFS: a FUSE-protocol client over a wsmfs_chan (wsm-fs-pci device or the self-test fake).
 * Milestone 2: read-only. See README.md for the design; the short version:
 *
 *  Nodes. struct wsmfs_node exists per FUSE nodeid the host told us about (LOOKUP reply or READDIRPLUS entry), with
 *    or without a vnode. It holds the attribute cache (fuse_attr + expiry), the "dentry" (parent nodeid + name, so a
 *    lookup of a name seen in READDIRPLUS needs no request) and nlookup (how many lookups the host counted; returned
 *    with FORGET when the node is dropped). Nodes without a vnode sit on an LRU and are trimmed with BATCH_FORGET.
 *    A node with a vnode is pinned and pins its parent node (so ".." always resolves).
 *  Vnodes. Created on demand from a node (vnode_create, VNCREATE_FLAVOR); the node caches vp + vid and re-validates
 *    with vnode_getwithvid (the WsmFs.c pattern). vnop_reclaim detaches the vnode and frees its per-vnode I/O state.
 *  Locks. wm->mtx (mount-wide, short critical sections, never held across a call into the VFS or the transport)
 *    protects the hashes, the LRU and node fields. io->mtx (per vnode) serializes open/close/read/readdir state and
 *    may be held across transport calls. Order: io->mtx -> wm->mtx -> channel mutex.
 *  Caches. Attributes: TTL from the host (attr_valid), overridable per mount (-o ttl=ms) or globally
 *    (sysctl vfs.wsmfs.attr_ttl_ms). Names: VFS name cache (cache_enter, incl. negative entries) + our dentry table.
 *    A directory whose mtime changes is cache_purge()d. READDIRPLUS primes both caches for every entry.
 *  Reads. Up to 1 MiB FUSE READs straight out of the slot's response area (no bounce buffer); the last chunk stays in
 *    its slot as a small cache, and a sequential reader gets the next chunk prefetched asynchronously.
 */
#include "wsmfs_kern.h"
#include "wsmfs_mount_args.h"

#include <sys/queue.h>
#include <sys/sysctl.h>

#define WSMFS_FSNAME        "wsmfs"
#define WSMFS_HASH_SIZE     4096u                 /* power of two */
#define WSMFS_TRIM_BATCH    512u
#define WSMFS_MAX_IO        (1024u * 1024u)       /* one FUSE READ / WRITE / READDIRPLUS */
#define WSMFS_IOSIZE        (1024u * 1024u)       /* st_blksize, f_iosize */
#define NS_PER_S            1000000000ULL

_Static_assert(sizeof(((struct dirent *)0)->d_ino) == 4, "expected legacy struct dirent (32-bit d_ino)");
_Static_assert(WSMFS_MAX_IO + sizeof(struct fuse_out_header) <= WSMFS_RSP_MAX, "1 MiB reply must fit a slot");

/* ---------------------------------------------------------------------------------------------------------------- */
/* tunables (sysctl vfs.wsmfs.*)                                                                                      */

static int wsmfs_attr_ttl_ms = -1;          /* >= 0 overrides the host's TTLs for every mount without -o ttl */
static int wsmfs_readdir_bytes = 512 * 1024;
static int wsmfs_max_held = 12;             /* slots that may be held as read cache / read-ahead (of 32) */
static int wsmfs_max_lru = 65536;           /* vnode-less nodes kept before BATCH_FORGET */
static int wsmfs_ra_enable = 1;
static int wsmfs_ring_ttl_ms = 60000;         /* default TTL when the device has an invalidation ring */
static int wsmfs_noxattr_set_errno = 0;        /* setxattr without -o xattr: 0 = accept and discard (EPERM breaks
                                                * cp -p / cp -R of files that carry xattrs); else this errno */

static struct {
	uint64_t fuse_lookup, dentry_hit, neg_enter, fuse_getattr, attr_hit, readdirplus, rd_entries, fuse_read,
	    ra_issued, ra_hit, ra_wasted, cache_hit, forgets, vnodes, reclaims, n_inode, n_entry, n_all;
} wsmfs_vst;

static volatile int32_t wsmfs_held = 0;    /* slots currently held by read caches */

/* ---------------------------------------------------------------------------------------------------------------- */
/* data structures                                                                                                    */

struct wsmfs_mount;

struct wsmfs_rchunk {
	struct wsmfs_slot *s;
	int                state;        /* 0 none, 1 in flight, 2 ready */
	off_t              off;
	uint32_t           req;          /* bytes asked for */
	uint32_t           len;          /* bytes received */
	uint64_t           unique;
	uint32_t           data_gen;
	const uint8_t     *data;
};

struct wsmfs_dirbuf {
	uint8_t   *buf;
	size_t     len;
	uint64_t   start;               /* FUSE offset this chunk was read from */
	uint32_t   n;
	uint32_t  *pos;                 /* record start of entry i in buf */
	uint64_t  *offs;                /* FUSE "next offset" after entry i */
	int        eof;                 /* host returned fewer bytes than asked: nothing after this chunk */
};

/* Per-vnode I/O state; exists exactly as long as the vnode (allocated in node_vget, freed in reclaim). */
struct wsmfs_nio {
	lck_mtx_t            *mtx;
	uint64_t              fh_rd;        /* FUSE handle opened O_RDONLY */
	uint32_t              open_rd;
	uint64_t              fh_wr;        /* FUSE handle opened O_RDWR (writers; readers use it too) */
	uint32_t              open_wr;
	volatile int          dir_dirty;    /* we changed this directory: next listing re-opens it */
	lck_mtx_t            *pg_mtx;       /* pager handle; never held while touching user memory */
	uint64_t              fh_pg;        /* handle for pagein/pageout (O_RDWR on a writable mount) */
	uint64_t              fh_dir;
	uint32_t              open_dir;
	uint64_t              fh_dir_ns;    /* when the OPENDIR snapshot was taken */
	struct wsmfs_rchunk   cur, ra;
	off_t                 seq_next;
	struct wsmfs_dirbuf  *db;
	char                 *link;         /* cached symlink target (VLNK), link_len bytes, no NUL */
	uint32_t              link_len;
	uint32_t              link_gen;     /* node data_gen when cached */
	uint64_t              link_expire;
};

struct wsmfs_node {
	LIST_ENTRY(wsmfs_node)  id_link;
	LIST_ENTRY(wsmfs_node)  name_link;
	TAILQ_ENTRY(wsmfs_node) lru_link;
	struct wsmfs_mount     *wm;
	uint64_t                nodeid;
	uint64_t                parent_id;
	uint64_t                nlookup;
	uint32_t                ref;            /* users outside wm->mtx */
	int                     in_lru;
	int                     vbusy;          /* vnode_create in progress */
	vnode_t                 vp;
	uint32_t                vid;
	struct wsmfs_nio       *io;             /* valid while vp != NULL */
	struct wsmfs_node      *pparent;        /* referenced parent while we have a vnode */
	char                   *name;           /* dentry (NUL terminated), NULL for root */
	uint32_t                namelen;
	uint32_t                name_hash;
	uint32_t                dentry_dir_gen; /* parent's dir_gen when the name was cached */
	uint32_t                dir_gen;        /* bumped when this directory's mtime changes */
	uint32_t                data_gen;       /* bumped when size/mtime change */
	uint64_t                entry_expire;   /* ns */
	uint64_t                attr_expire;    /* ns */
	uint64_t                local_mod_ns;   /* last change made through this mount (write/setattr/create/pageout) */
	struct fuse_attr        attr;
};

LIST_HEAD(wsmfs_nhead, wsmfs_node);
TAILQ_HEAD(wsmfs_lruhead, wsmfs_node);

struct wsmfs_mount {
	mount_t                 mp;
	struct wsmfs_chan      *ch;
	lck_mtx_t              *mtx;
	lck_mtx_t              *trim_mtx;
	uint32_t                gen;            /* channel generation at INIT */
	int                     stale_logged;
	int                     is_fake;
	int                     has_ring;       /* device pushes host-side invalidations: long default TTLs are safe */
	int                     subscribed;
	int                     noxattr;        /* -o noxattr */
	volatile uint64_t       unique;
	uint32_t                fuse_minor;
	uint32_t                max_write;
	uint32_t                max_read;
	uint32_t                init_flags;
	uid_t                   uid;
	gid_t                   gid;
	int32_t                 ttl_ms;
	struct wsmfs_nhead     *idhash;
	struct wsmfs_nhead     *namehash;
	struct wsmfs_lruhead    lru;
	uint32_t                lru_count;
	uint32_t                nnodes;
	struct wsmfs_node      *root;
	struct fuse_forget_one *forget_buf;
	struct fuse_kstatfs     statfs;
	uint64_t                statfs_expire;
	uint32_t                fsid;
	struct timespec         mount_time;
};

static int (**wsmfs_vnodeop_p)(void *) = NULL;
static vfstable_t g_vfstable = NULL;

#define VTON(vp)   ((struct wsmfs_node *)vnode_fsnode(vp))

/* ---------------------------------------------------------------------------------------------------------------- */
/* small helpers                                                                                                      */

/* Linux errno (FUSE wire) -> Darwin errno. 1..34 are identical except 11 (EAGAIN on Linux, EDEADLK on Darwin). */
static int
errno_from_linux(int e)
{
	if (e <= 0) {
		return EIO;
	}
	if (e <= 34 && e != 11) {
		return e;
	}
	switch (e) {
	case 11:  return EAGAIN;
	case 35:  return EDEADLK;
	case 36:  return ENAMETOOLONG;
	case 37:  return ENOLCK;
	case 38:  return ENOSYS;
	case 39:  return ENOTEMPTY;
	case 40:  return ELOOP;
	case 61:  return ENOATTR;       /* ENODATA */
	case 75:  return EOVERFLOW;
	case 95:  return ENOTSUP;       /* EOPNOTSUPP */
	case 110: return ETIMEDOUT;
	case 122: return EDQUOT;
	default:  return EIO;
	}
}

static uint32_t
name_hash(const char *s, size_t n)
{
	uint32_t h = 2166136261u;
	size_t i;
	for (i = 0; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 16777619u;
	}
	return h;
}

static inline uint32_t
id_bucket(uint64_t id)
{
	return (uint32_t)((id ^ (id >> 17)) * 2654435761u) & (WSMFS_HASH_SIZE - 1);
}

static inline uint32_t
name_bucket(uint64_t parent, uint32_t h)
{
	return (h ^ (uint32_t)(parent * 2654435761u)) & (WSMFS_HASH_SIZE - 1);
}

static enum vtype
vtype_of_mode(uint32_t mode)
{
	switch (mode & FUSE_S_IFMT) {
	case FUSE_S_IFDIR: return VDIR;
	case FUSE_S_IFLNK: return VLNK;
	default:           return VREG;
	}
}

static uint64_t
ttl_ns(struct wsmfs_mount *wm, uint64_t sec, uint32_t nsec)
{
	int ms = wm->ttl_ms >= 0 ? wm->ttl_ms : wsmfs_attr_ttl_ms;
	if (ms < 0 && wm->has_ring) {
		ms = wsmfs_ring_ttl_ms;   /* the invalidation ring keeps long-lived caches coherent */
	}
	if (ms >= 0) {
		return (uint64_t)ms * 1000000ULL;
	}
	if (sec > 86400) {
		sec = 86400;
	}
	return sec * NS_PER_S + (nsec < NS_PER_S ? nsec : 0);
}

static int
mount_stale(struct wsmfs_mount *wm)
{
	if (wsmfs_chan_generation(wm->ch) != wm->gen) {
		if (!wm->stale_logged) {
			wm->stale_logged = 1;
			WSMFS_LOG("mount %s: host restarted (EPOCH changed): all requests fail with EIO; remount",
			    vfs_statfs(wm->mp)->f_mntonname);
		}
		return 1;
	}
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* FUSE request plumbing                                                                                              */

static void
fuse_fill_hdr(struct wsmfs_mount *wm, struct fuse_in_header *h, uint32_t opcode, uint64_t nodeid, size_t arglen,
    vfs_context_t ctx)
{
	kauth_cred_t cred = ctx ? vfs_context_ucred(ctx) : NULL;

	bzero(h, sizeof(*h));
	h->len = (uint32_t)(sizeof(*h) + arglen);
	h->opcode = opcode;
	h->unique = __atomic_add_fetch(&wm->unique, 1, __ATOMIC_RELAXED);
	h->nodeid = nodeid;
	h->uid = cred ? kauth_cred_getuid(cred) : 0;
	h->gid = cred ? kauth_cred_getgid(cred) : 0;
	h->pid = ctx ? (uint32_t)vfs_context_pid(ctx) : 0;
}

/* Validate a reply in place. Returns 0 (payload in pl, plen), a translated host errno, or EIO for garbage. */
static int
fuse_check_reply(const uint8_t *rsp, size_t len, uint64_t unique, const uint8_t **pl, size_t *plen)
{
	struct fuse_out_header oh;

	if (len < sizeof(oh)) {
		WSMFS_LOG("short reply (%lu bytes) for unique %llu", (unsigned long)len, (unsigned long long)unique);
		return EIO;
	}
	memcpy(&oh, rsp, sizeof(oh));
	if (oh.len != len || oh.unique != unique) {
		WSMFS_LOG("bad reply header: len %u/%lu unique %llu/%llu", oh.len, (unsigned long)len,
		    (unsigned long long)oh.unique, (unsigned long long)unique);
		return EIO;
	}
	if (oh.error != 0) {
		if (oh.error > 0 || oh.error < -4095) {
			return EIO;
		}
		return errno_from_linux(-oh.error);
	}
	*pl = rsp + sizeof(oh);
	*plen = len - sizeof(oh);
	return 0;
}

/*
 * Synchronous request with up to two argument parts and a small fixed-size reply (<= 256 bytes payload).
 * out_min..out_max bounds the payload length; the payload is copied to `out`.
 */
static int
fuse_simple(struct wsmfs_mount *wm, vfs_context_t ctx, uint32_t opcode, uint64_t nodeid,
    const void *a1, size_t l1, const void *a2, size_t l2, void *out, size_t out_min, size_t out_max, size_t *out_len)
{
	struct fuse_in_header h;
	struct wsmfs_iov iov[3];
	uint8_t rsp[sizeof(struct fuse_out_header) + 256];
	const uint8_t *pl = NULL;
	size_t rl = 0, plen = 0;
	int err, n = 1;

	if (out_max > 256) {
		return EINVAL;
	}
	if (mount_stale(wm)) {
		return EIO;
	}
	fuse_fill_hdr(wm, &h, opcode, nodeid, l1 + l2, ctx);
	iov[0].base = &h;
	iov[0].len = sizeof(h);
	if (l1) {
		iov[n].base = a1;
		iov[n++].len = l1;
	}
	if (l2) {
		iov[n].base = a2;
		iov[n++].len = l2;
	}
	err = wsmfs_call(wm->ch, iov, n, rsp, sizeof(rsp), &rl);
	if (err) {
		return err;
	}
	err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
	if (err) {
		return err;
	}
	if (plen < out_min || plen > out_max) {
		WSMFS_LOG("opcode %u: reply payload %lu not in [%lu, %lu]", opcode, (unsigned long)plen,
		    (unsigned long)out_min, (unsigned long)out_max);
		return EIO;
	}
	if (plen) {
		memcpy(out, pl, plen);
	}
	if (out_len) {
		*out_len = plen;
	}
	return 0;
}

/* Like fuse_simple, for replies up to out_max bytes (heap buffer): READLINK. Returns the payload length in *out_len. */
static int
fuse_call_var(struct wsmfs_mount *wm, vfs_context_t ctx, uint32_t opcode, uint64_t nodeid, const void *a1, size_t l1,
    void *out, size_t out_max, size_t *out_len)
{
	struct fuse_in_header h;
	struct wsmfs_iov iov[2];
	size_t cap = sizeof(struct fuse_out_header) + out_max, rl = 0, plen = 0;
	const uint8_t *pl = NULL;
	uint8_t *rsp;
	int err, n = 1;

	*out_len = 0;
	if (mount_stale(wm)) {
		return EIO;
	}
	rsp = (uint8_t *)wsmfs_zalloc(cap);
	if (rsp == NULL) {
		return ENOMEM;
	}
	fuse_fill_hdr(wm, &h, opcode, nodeid, l1, ctx);
	iov[0].base = &h;
	iov[0].len = sizeof(h);
	if (l1) {
		iov[n].base = a1;
		iov[n++].len = l1;
	}
	err = wsmfs_call(wm->ch, iov, n, rsp, cap, &rl);
	if (err == 0) {
		err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
	}
	if (err == 0 && plen > out_max) {
		err = EIO;
	}
	if (err == 0) {
		memcpy(out, pl, plen);
		*out_len = plen;
	}
	wsmfs_free(rsp, cap);
	return err;
}

static int
fuse_release(struct wsmfs_mount *wm, uint64_t nodeid, uint64_t fh, int dir, int nowait)
{
	struct fuse_release_in ri;
	struct fuse_in_header h;
	struct wsmfs_iov iov[2];

	if (mount_stale(wm) || wsmfs_chan_is_dead(wm->ch)) {
		return 0;   /* the host lost the handle anyway */
	}
	bzero(&ri, sizeof(ri));
	ri.fh = fh;
	if (!nowait) {
		return fuse_simple(wm, NULL, dir ? FUSE_RELEASEDIR : FUSE_RELEASE, nodeid, &ri, sizeof(ri), NULL, 0, NULL,
		    0, 0, NULL);
	}
	fuse_fill_hdr(wm, &h, dir ? FUSE_RELEASEDIR : FUSE_RELEASE, nodeid, sizeof(ri), NULL);
	iov[0].base = &h;
	iov[0].len = sizeof(h);
	iov[1].base = &ri;
	iov[1].len = sizeof(ri);
	return wsmfs_call_nowait(wm->ch, iov, 2, 0);
}

static int
fuse_batch_forget(struct wsmfs_mount *wm, const struct fuse_forget_one *f, uint32_t n)
{
	struct fuse_in_header h;
	struct fuse_batch_forget_in b;
	struct wsmfs_iov iov[3];

	if (n == 0 || mount_stale(wm) || wsmfs_chan_is_dead(wm->ch)) {
		return 0;
	}
	bzero(&b, sizeof(b));
	b.count = n;
	fuse_fill_hdr(wm, &h, FUSE_BATCH_FORGET, 0, sizeof(b) + n * sizeof(*f), NULL);
	iov[0].base = &h;
	iov[0].len = sizeof(h);
	iov[1].base = &b;
	iov[1].len = sizeof(b);
	iov[2].base = f;
	iov[2].len = n * sizeof(*f);
	wsmfs_vst.forgets += n;
	return wsmfs_call_nowait(wm->ch, iov, 3, 0);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* node table                                                                                                         */

static struct wsmfs_node *
node_find_locked(struct wsmfs_mount *wm, uint64_t nodeid)
{
	struct wsmfs_node *n;
	LIST_FOREACH(n, &wm->idhash[id_bucket(nodeid)], id_link) {
		if (n->nodeid == nodeid) {
			return n;
		}
	}
	return NULL;
}

static struct wsmfs_node *
dentry_find_locked(struct wsmfs_mount *wm, uint64_t parent, const char *name, uint32_t len, uint32_t h)
{
	struct wsmfs_node *n;
	LIST_FOREACH(n, &wm->namehash[name_bucket(parent, h)], name_link) {
		if (n->parent_id == parent && n->name_hash == h && n->namelen == len && memcmp(n->name, name, len) == 0) {
			return n;
		}
	}
	return NULL;
}

static void
lru_remove_locked(struct wsmfs_mount *wm, struct wsmfs_node *n)
{
	if (n->in_lru) {
		TAILQ_REMOVE(&wm->lru, n, lru_link);
		n->in_lru = 0;
		wm->lru_count--;
	}
}

static void
node_ref_locked(struct wsmfs_node *n)
{
	lru_remove_locked(n->wm, n);
	n->ref++;
}

static void
node_rele_locked(struct wsmfs_node *n)
{
	struct wsmfs_mount *wm = n->wm;

	if (n->ref == 0) {
		WSMFS_LOG("node %llu: ref underflow (bug)", (unsigned long long)n->nodeid);
		return;
	}
	n->ref--;
	if (n->ref == 0 && n->vp == NULLVP && !n->vbusy && n != wm->root && !n->in_lru) {
		TAILQ_INSERT_TAIL(&wm->lru, n, lru_link);
		n->in_lru = 1;
		wm->lru_count++;
	}
}

static void
node_rele(struct wsmfs_node *n)
{
	struct wsmfs_mount *wm = n->wm;
	lck_mtx_lock(wm->mtx);
	node_rele_locked(n);
	lck_mtx_unlock(wm->mtx);
}

static void
dentry_unhash_locked(struct wsmfs_node *n)
{
	if (n->name != NULL) {
		LIST_REMOVE(n, name_link);
		wsmfs_free(n->name, n->namelen + 1);
		n->name = NULL;
		n->namelen = 0;
	}
}

static void
node_free(struct wsmfs_node *n)
{
	/* caller unhashed it (id + name) and it is in no list */
	if (n->name != NULL) {
		wsmfs_free(n->name, n->namelen + 1);
	}
	wsmfs_free(n, sizeof(*n));
}

/* Store attributes from the host; returns 1 if the size or mtime changed (caller may need ubc_setsize/cache_purge). */
static int
node_set_attr_locked(struct wsmfs_node *n, const struct fuse_attr *a, uint64_t attr_ttl)
{
	int changed = n->attr_expire != 0 &&
	    (n->attr.size != a->size || n->attr.mtime != a->mtime || n->attr.mtimensec != a->mtimensec);

	n->attr = *a;
	n->attr_expire = wsmfs_now_ns() + attr_ttl;
	if (changed) {
		n->data_gen++;
		n->dir_gen++;
	}
	return changed;
}

/*
 * Record one entry reply (LOOKUP / READDIRPLUS): find or create the node, count the lookup, refresh attributes and
 * the dentry. Returns the node with a reference (caller must node_rele) or NULL (ENOMEM; the lookup is then
 * forgotten immediately so the host's count stays exact).
 */
static struct wsmfs_node *
node_from_entry_locked(struct wsmfs_mount *wm, struct wsmfs_node *dir, const char *name, uint32_t len,
    const struct fuse_entry_out *e, int *attr_changed)
{
	struct wsmfs_node *n;
	uint32_t h = name_hash(name, len);

	*attr_changed = 0;
	n = node_find_locked(wm, e->nodeid);
	if (n == NULL) {
		n = (struct wsmfs_node *)wsmfs_zalloc(sizeof(*n));
		if (n == NULL) {
			return NULL;
		}
		n->wm = wm;
		n->nodeid = e->nodeid;
		LIST_INSERT_HEAD(&wm->idhash[id_bucket(e->nodeid)], n, id_link);
		wm->nnodes++;
	}
	n->nlookup++;
	*attr_changed = node_set_attr_locked(n, &e->attr, ttl_ns(wm, e->attr_valid, e->attr_valid_nsec));
	n->entry_expire = wsmfs_now_ns() + ttl_ns(wm, e->entry_valid, e->entry_valid_nsec);

	if (n->name == NULL || n->parent_id != dir->nodeid || n->namelen != len || memcmp(n->name, name, len) != 0) {
		char *nm = (char *)wsmfs_zalloc(len + 1);
		dentry_unhash_locked(n);
		if (nm != NULL) {
			memcpy(nm, name, len);
			n->name = nm;
			n->namelen = len;
			n->name_hash = h;
			LIST_INSERT_HEAD(&wm->namehash[name_bucket(dir->nodeid, h)], n, name_link);
		}
	}
	n->parent_id = dir->nodeid;
	n->dentry_dir_gen = dir->dir_gen;
	node_ref_locked(n);
	return n;
}

/* Drop vnode-less nodes beyond the LRU limit, telling the host with BATCH_FORGET. */
static void
wm_trim(struct wsmfs_mount *wm)
{
	struct wsmfs_node *victims[64];
	uint32_t nv, nf;

	if (wm->lru_count <= (uint32_t)wsmfs_max_lru) {
		return;
	}
	lck_mtx_lock(wm->trim_mtx);
	for (;;) {
		nf = 0;
		lck_mtx_lock(wm->mtx);
		nv = 0;
		while (wm->lru_count > (uint32_t)wsmfs_max_lru && nv < 64) {
			struct wsmfs_node *n = TAILQ_FIRST(&wm->lru);
			lru_remove_locked(wm, n);
			LIST_REMOVE(n, id_link);
			dentry_unhash_locked(n);
			wm->nnodes--;
			if (n->nlookup) {
				wm->forget_buf[nf].nodeid = n->nodeid;
				wm->forget_buf[nf].nlookup = n->nlookup;
				nf++;
			}
			victims[nv++] = n;
		}
		lck_mtx_unlock(wm->mtx);
		if (nv == 0) {
			break;
		}
		(void)fuse_batch_forget(wm, wm->forget_buf, nf);
		while (nv) {
			node_free(victims[--nv]);
		}
	}
	lck_mtx_unlock(wm->trim_mtx);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* vnodes                                                                                                             */

static void
nio_free(struct wsmfs_nio *io)
{
	if (io == NULL) {
		return;
	}
	if (io->mtx) {
		lck_mtx_free(io->mtx, wsmfs_lck_grp);
	}
	if (io->pg_mtx) {
		lck_mtx_free(io->pg_mtx, wsmfs_lck_grp);
	}
	if (io->link) {
		wsmfs_free(io->link, io->link_len);
	}
	wsmfs_free(io, sizeof(*io));
}

/*
 * Return n's vnode with an iocount (caller vnode_put()s), creating it if needed. Caller holds a node reference.
 * dvp/cnp (optional) let vnode_create enter the name in the VFS name cache.
 */
static int
node_vget(struct wsmfs_node *n, vnode_t dvp, struct componentname *cnp, vnode_t *vpp)
{
	struct wsmfs_mount *wm = n->wm;
	struct vnode_fsparam param;
	struct wsmfs_nio *io;
	struct fuse_attr attr;
	uint64_t deadline = wsmfs_now_ns() + 5 * NS_PER_S;
	int makeentry = cnp != NULL && dvp != NULLVP && (cnp->cn_flags & MAKEENTRY) && ttl_ns(wm, 1, 0) > 0;
	vnode_t vp;
	uint32_t vid;
	int err;

	*vpp = NULLVP;
	lck_mtx_lock(wm->mtx);
	for (;;) {
		struct timespec ts = { 0, 10 * 1000 * 1000 };
		if (wsmfs_now_ns() > deadline) {
			lck_mtx_unlock(wm->mtx);
			WSMFS_LOG("node %llu: vnode stuck in creation/reclaim for 5 s", (unsigned long long)n->nodeid);
			return EIO;
		}
		if (n->vbusy) {
			(void)msleep(&n->vbusy, wm->mtx, PINOD, "wsmfs_vbusy", &ts);
			continue;
		}
		if (n->vp != NULLVP) {
			vp = n->vp;
			vid = n->vid;
			lck_mtx_unlock(wm->mtx);
			if (vnode_getwithvid(vp, vid) == 0) {
				if (vnode_vtype(vp) != vtype_of_mode(n->attr.mode)) {
					/* the host path changed type (file <-> dir): retire this vnode */
					cache_purge(vp);
					(void)vnode_recycle(vp);
					vnode_put(vp);
					return EIO;
				}
				if (makeentry) {
					cache_enter(dvp, vp, cnp);
				}
				*vpp = vp;
				return 0;
			}
			/* being reclaimed: wait for vnop_reclaim to clear the slot */
			lck_mtx_lock(wm->mtx);
			if (n->vp == vp && n->vid == vid) {
				(void)msleep(&n->vbusy, wm->mtx, PINOD, "wsmfs_vrcl", &ts);
			}
			continue;
		}
		n->vbusy = 1;
		attr = n->attr;
		break;
	}
	lck_mtx_unlock(wm->mtx);

	io = (struct wsmfs_nio *)wsmfs_zalloc(sizeof(*io));
	if (io != NULL) {
		io->mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
		io->pg_mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	}
	if (io == NULL || io->mtx == NULL || io->pg_mtx == NULL) {
		nio_free(io);
		lck_mtx_lock(wm->mtx);
		n->vbusy = 0;
		wakeup(&n->vbusy);
		lck_mtx_unlock(wm->mtx);
		return ENOMEM;
	}

	bzero(&param, sizeof(param));
	param.vnfs_mp = wm->mp;
	param.vnfs_vtype = vtype_of_mode(attr.mode);
	param.vnfs_str = WSMFS_FSNAME;
	param.vnfs_dvp = (n == wm->root) ? NULLVP : dvp;
	param.vnfs_fsnode = n;
	param.vnfs_vops = wsmfs_vnodeop_p;
	param.vnfs_markroot = (n == wm->root);
	param.vnfs_marksystem = 0;
	param.vnfs_rdev = 0;
	param.vnfs_filesize = (param.vnfs_vtype == VREG) ? (off_t)attr.size : 0;
	param.vnfs_cnp = (n == wm->root) ? NULL : cnp;
	param.vnfs_flags = (makeentry && n != wm->root) ? 0 : VNFS_NOCACHE;

	vp = NULLVP;
	err = vnode_create(VNCREATE_FLAVOR, (uint32_t)sizeof(param), &param, &vp);

	lck_mtx_lock(wm->mtx);
	n->vbusy = 0;
	if (err == 0 && vp != NULLVP) {
		n->vp = vp;
		n->vid = vnode_vid(vp);
		n->io = io;
		lru_remove_locked(wm, n);
		if (n->pparent == NULL && n != wm->root) {
			struct wsmfs_node *p = node_find_locked(wm, n->parent_id);
			if (p != NULL && p != n) {
				node_ref_locked(p);
				n->pparent = p;
			}
		}
		wsmfs_vst.vnodes++;
	}
	wakeup(&n->vbusy);
	lck_mtx_unlock(wm->mtx);

	if (err != 0 || vp == NULLVP) {
		nio_free(io);
		WSMFS_LOG("vnode_create(node %llu) failed: %d", (unsigned long long)n->nodeid, err);
		return err ? err : EIO;
	}
	*vpp = vp;
	return 0;
}

/* Attributes for n, from the cache or a FUSE GETATTR. Returns a copy in *out. */
static int
node_getattr(struct wsmfs_node *n, vnode_t vp, vfs_context_t ctx, int force, struct fuse_attr *out)
{
	struct wsmfs_mount *wm = n->wm;
	struct fuse_getattr_in gi;
	struct fuse_attr_out ao;
	int changed, err;

	lck_mtx_lock(wm->mtx);
	if (!force && n->attr_expire != 0 && wsmfs_now_ns() < n->attr_expire) {
		*out = n->attr;
		lck_mtx_unlock(wm->mtx);
		wsmfs_vst.attr_hit++;
		return 0;
	}
	lck_mtx_unlock(wm->mtx);

	bzero(&gi, sizeof(gi));
	wsmfs_vst.fuse_getattr++;
	err = fuse_simple(wm, ctx, FUSE_GETATTR, n->nodeid, &gi, sizeof(gi), NULL, 0, &ao, sizeof(ao), sizeof(ao), NULL);
	if (err == ENOENT && vp != NULLVP) {
		cache_purge(vp);
	}
	if (err) {
		return err;
	}
	lck_mtx_lock(wm->mtx);
	changed = node_set_attr_locked(n, &ao.attr, ttl_ns(wm, ao.attr_valid, ao.attr_valid_nsec));
	*out = n->attr;
	lck_mtx_unlock(wm->mtx);

	if (vp != NULLVP && vnode_vtype(vp) == VREG && ubc_getsize(vp) != (off_t)out->size) {
		(void)ubc_setsize(vp, (off_t)out->size);   /* e.g. after a ring INODE invalidation (no "changed" seen) */
	}
	if (changed && vp != NULLVP) {
		if (vnode_vtype(vp) == VDIR) {
			cache_purge(vp);          /* children may have been added/removed on the host */
		} else if (vnode_vtype(vp) == VREG) {
			(void)ubc_setsize(vp, (off_t)out->size);
			if (ubc_pages_resident(vp)) {
				(void)ubc_msync(vp, 0, (off_t)out->size, NULL, UBC_PUSHDIRTY | UBC_SYNC | UBC_INVALIDATE);
			}
		}
	}
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* host-side change notifications (invalidation ring, wsm_fs_proto.h)                                                 */

/* Drop cached data of a regular file (mmap'ed pages included). Called with no io/pg lock held. */
static void
vnode_drop_data(vnode_t vp)
{
	if (vnode_vtype(vp) == VREG && ubc_pages_resident(vp)) {
		(void)ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC | UBC_INVALIDATE);
	}
}

static void
notify_inode(struct wsmfs_mount *wm, uint64_t nodeid)
{
	struct wsmfs_node *n;
	vnode_t vp = NULLVP;
	uint32_t vid = 0;

	lck_mtx_lock(wm->mtx);
	n = node_find_locked(wm, nodeid);
	if (n != NULL) {
		n->attr_expire = 0;   /* next stat asks the host */
		n->data_gen++;        /* read chunks cached in slots are dropped by the next read */
		vp = n->vp;
		vid = n->vid;
	}
	lck_mtx_unlock(wm->mtx);
	if (vp != NULLVP && vnode_getwithvid(vp, vid) == 0) {
		vnode_drop_data(vp);
		vnode_put(vp);
	}
}

static void
notify_entry(struct wsmfs_mount *wm, uint64_t dirid, const char *name, uint32_t len)
{
	struct wsmfs_node *dn, *c = NULL;
	vnode_t dvp = NULLVP, cvp = NULLVP;
	uint32_t dvid = 0, cvid = 0;

	lck_mtx_lock(wm->mtx);
	dn = node_find_locked(wm, dirid);
	if (len > 0) {
		c = dentry_find_locked(wm, dirid, name, len, name_hash(name, len));
	}
	if (c != NULL) {
		dentry_unhash_locked(c);   /* next lookup of this name asks the host */
		c->attr_expire = 0;
		cvp = c->vp;
		cvid = c->vid;
	}
	if (dn != NULL) {
		dn->attr_expire = 0;
		dvp = dn->vp;
		dvid = dn->vid;
	}
	lck_mtx_unlock(wm->mtx);

	if (cvp != NULLVP && vnode_getwithvid(cvp, cvid) == 0) {
		cache_purge(cvp);
		vnode_put(cvp);
	}
	if (dvp != NULLVP && vnode_getwithvid(dvp, dvid) == 0) {
		if (c != NULL) {
			cache_purge_negatives(dvp);   /* a name may also have appeared */
		} else {
			/* we do not know the name (never looked up here, or a different normalization): purge the whole
			 * directory from the VFS name cache; our own dentries refill it without host requests */
			cache_purge(dvp);
		}
		if (VTON(dvp) != NULL && VTON(dvp)->io != NULL) {
			VTON(dvp)->io->dir_dirty = 1;   /* re-read the listing */
		}
		vnode_put(dvp);
	}
}

/* ALL / overflow: everything may be stale. */
static void
notify_all(struct wsmfs_mount *wm)
{
	struct { vnode_t vp; uint32_t vid; } *v = NULL;
	uint32_t i, cnt = 0, nv = 0;
	struct wsmfs_node *n;

	lck_mtx_lock(wm->mtx);
	for (i = 0; i < WSMFS_HASH_SIZE; i++) {
		LIST_FOREACH(n, &wm->idhash[i], id_link) {
			n->attr_expire = 0;
			n->data_gen++;
			n->dir_gen++;   /* invalidates every dentry below this directory */
			if (n->vp != NULLVP) {
				cnt++;
			}
		}
	}
	lck_mtx_unlock(wm->mtx);
	if (cnt == 0) {
		return;
	}
	v = wsmfs_zalloc(cnt * sizeof(*v));
	if (v != NULL) {
		lck_mtx_lock(wm->mtx);
		for (i = 0; i < WSMFS_HASH_SIZE && nv < cnt; i++) {
			LIST_FOREACH(n, &wm->idhash[i], id_link) {
				if (n->vp != NULLVP && nv < cnt) {
					v[nv].vp = n->vp;
					v[nv].vid = n->vid;
					nv++;
				}
			}
		}
		lck_mtx_unlock(wm->mtx);
	}
	for (i = 0; i < nv; i++) {
		if (vnode_getwithvid(v[i].vp, v[i].vid) == 0) {
			struct wsmfs_node *vn = VTON(v[i].vp);
			cache_purge(v[i].vp);
			vnode_drop_data(v[i].vp);
			if (vn != NULL && vn->io != NULL && vnode_vtype(v[i].vp) == VDIR) {
				vn->io->dir_dirty = 1;
			}
			vnode_put(v[i].vp);
		}
	}
	if (v != NULL) {
		wsmfs_free(v, cnt * sizeof(*v));
	} else {
		WSMFS_LOG("notify ALL: no memory for the vnode list; name cache entries expire by TTL");
	}
}

/* Ring callback (wsmfs_chan_notify_drain): runs serialized, in the draining thread, with no wsmfs lock held. */
static void
wm_notify(void *arg, const struct wsmfs_notify *e)
{
	struct wsmfs_mount *wm = (struct wsmfs_mount *)arg;

	if (e == NULL || e->kind == WSMFS_NOTIFY_ALL) {
		notify_all(wm);
		wsmfs_vst.n_all++;
	} else if (e->kind == WSMFS_NOTIFY_INODE) {
		notify_inode(wm, e->nodeid);
		wsmfs_vst.n_inode++;
	} else if (e->kind == WSMFS_NOTIFY_ENTRY) {
		notify_entry(wm, e->nodeid, (const char *)e->name, e->name_len <= WSMFS_NOTIFY_NAME_MAX ? e->name_len : 0);
		wsmfs_vst.n_entry++;
	}
}

/* Cheap (two loads when the ring is empty). Call at the start of every vnop that trusts cached state, never with a
 * wsmfs lock held (callbacks take wm->mtx and may page out). */
static inline void
wm_sync(struct wsmfs_mount *wm)
{
	if (wm->has_ring) {
		wsmfs_chan_notify_drain(wm->ch);
	}
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* VFS operations                                                                                                     */

static void
wm_free(struct wsmfs_mount *wm)
{
	uint32_t i;

	if (wm == NULL) {
		return;
	}
	if (wm->idhash != NULL) {
		for (i = 0; i < WSMFS_HASH_SIZE; i++) {
			struct wsmfs_node *n;
			while ((n = LIST_FIRST(&wm->idhash[i])) != NULL) {
				LIST_REMOVE(n, id_link);
				if (n->name != NULL) {
					LIST_REMOVE(n, name_link);
				}
				node_free(n);
			}
		}
		wsmfs_free(wm->idhash, WSMFS_HASH_SIZE * sizeof(*wm->idhash));
	}
	wsmfs_free(wm->namehash, WSMFS_HASH_SIZE * sizeof(*wm->namehash));
	wsmfs_free(wm->forget_buf, WSMFS_TRIM_BATCH * sizeof(*wm->forget_buf));
	if (wm->trim_mtx) {
		lck_mtx_free(wm->trim_mtx, wsmfs_lck_grp);
	}
	if (wm->mtx) {
		lck_mtx_free(wm->mtx, wsmfs_lck_grp);
	}
	if (wm->ch) {
		if (wm->subscribed) {
			wsmfs_chan_notify_unsubscribe(wm->ch, wm_notify, wm);   /* waits out a running callback */
		}
		wsmfs_chan_unref(wm->ch);
	}
	wsmfs_free(wm, sizeof(*wm));
}

static int
wsmfs_init_handshake(struct wsmfs_mount *wm, vfs_context_t ctx)
{
	struct fuse_init_in in;
	struct fuse_init_out out;
	size_t olen = 0;
	int err;

	bzero(&in, sizeof(in));
	in.major = FUSE_KERNEL_VERSION;
	in.minor = FUSE_KERNEL_MINOR_WANTED;
	in.max_readahead = WSMFS_MAX_IO;
	in.flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_DO_READDIRPLUS | FUSE_READDIRPLUS_AUTO | FUSE_MAX_PAGES;
	bzero(&out, sizeof(out));
	err = fuse_simple(wm, ctx, FUSE_INIT, 0, &in, sizeof(in), NULL, 0, &out, 24, sizeof(out), &olen);
	if (err) {
		WSMFS_LOG("FUSE_INIT failed: %d", err);
		return err;
	}
	if (out.major != FUSE_KERNEL_VERSION || out.minor < 12) {
		WSMFS_LOG("FUSE_INIT: host speaks %u.%u, need 7.12+", out.major, out.minor);
		return ENOTSUP;
	}
	wm->fuse_minor = out.minor < FUSE_KERNEL_MINOR_WANTED ? out.minor : FUSE_KERNEL_MINOR_WANTED;
	wm->init_flags = out.flags;
	wm->max_write = out.max_write;
	if (wm->max_write == 0 || wm->max_write > WSMFS_MAX_IO) {
		wm->max_write = out.max_write ? WSMFS_MAX_IO : 4096;
	}
	wm->max_read = WSMFS_MAX_IO;
	WSMFS_LOG("FUSE_INIT: host %u.%u (using minor %u), flags 0x%x, max_write %u, max_readahead %u, max_pages %u",
	    out.major, out.minor, wm->fuse_minor, out.flags, out.max_write, out.max_readahead,
	    olen >= 64 ? out.max_pages : 0);
	if (!(out.flags & FUSE_DO_READDIRPLUS)) {
		WSMFS_LOG("FUSE_INIT: host did not grant DO_READDIRPLUS; READDIRPLUS will be tried anyway");
	}
	return 0;
}

static int
wsmfs_vfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	struct wsmfs_mount_args args;
	struct wsmfs_mount *wm = NULL;
	struct vfsstatfs *sfs;
	struct fuse_getattr_in gi;
	struct fuse_attr_out ao;
	kauth_cred_t cred = vfs_context_ucred(ctx);
	int err;

	(void)devvp;
	if (vfs_flags(mp) & MNT_UPDATE) {
		return ENOTSUP;
	}
	bzero(&args, sizeof(args));
	args.uid = kauth_cred_getuid(cred);
	args.gid = kauth_cred_getgid(cred);
	args.attr_ttl_ms = -1;
	if (data != USER_ADDR_NULL) {
		struct wsmfs_mount_args ua;
		err = copyin(data, &ua, sizeof(ua));
		if (err) {
			return err;
		}
		if (ua.magic != WSMFS_ARGS_MAGIC || ua.version != WSMFS_ARGS_VERSION) {
			return EINVAL;
		}
		args = ua;
	}

	wm = (struct wsmfs_mount *)wsmfs_zalloc(sizeof(*wm));
	if (wm == NULL) {
		return ENOMEM;
	}
	wm->mp = mp;
	wm->uid = args.uid;
	wm->gid = args.gid;
	wm->ttl_ms = args.attr_ttl_ms < -1 ? -1 : args.attr_ttl_ms;
	wm->noxattr = (args.flags & WSMFS_MNT_XATTR) == 0;   /* default: no xattrs (no "._" files on the host) */
	TAILQ_INIT(&wm->lru);
	nanotime(&wm->mount_time);
	wm->mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	wm->trim_mtx = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	wm->idhash = (struct wsmfs_nhead *)wsmfs_zalloc(WSMFS_HASH_SIZE * sizeof(*wm->idhash));
	wm->namehash = (struct wsmfs_nhead *)wsmfs_zalloc(WSMFS_HASH_SIZE * sizeof(*wm->namehash));
	wm->forget_buf = (struct fuse_forget_one *)wsmfs_zalloc(WSMFS_TRIM_BATCH * sizeof(*wm->forget_buf));
	if (!wm->mtx || !wm->trim_mtx || !wm->idhash || !wm->namehash || !wm->forget_buf) {
		err = ENOMEM;
		goto fail;
	}

	if (args.flags & WSMFS_MNT_FAKE) {
#if WSMFS_SELFTEST
		err = wsmfs_chan_get_fake(&wm->ch);
		wm->is_fake = 1;
#else
		err = ENOTSUP;
#endif
	} else {
		err = wsmfs_chan_get_default(&wm->ch);
	}
	if (err) {
		WSMFS_LOG("mount: no %s channel (%d)", (args.flags & WSMFS_MNT_FAKE) ? "fake" : "wsm-fs-pci", err);
		goto fail;
	}
	wm->gen = wsmfs_chan_generation(wm->ch);
	wm->has_ring = wsmfs_chan_has_ring(wm->ch);

	err = wsmfs_init_handshake(wm, ctx);
	if (err) {
		goto fail;
	}

	/* root node: nodeid 1, never forgotten, never on the LRU */
	bzero(&gi, sizeof(gi));
	err = fuse_simple(wm, ctx, FUSE_GETATTR, FUSE_ROOT_ID, &gi, sizeof(gi), NULL, 0, &ao, sizeof(ao), sizeof(ao), NULL);
	if (err) {
		WSMFS_LOG("mount: GETATTR(root) failed: %d", err);
		goto fail;
	}
	if ((ao.attr.mode & FUSE_S_IFMT) != FUSE_S_IFDIR) {
		WSMFS_LOG("mount: host root is not a directory (mode 0%o)", ao.attr.mode);
		err = ENOTDIR;
		goto fail;
	}
	wm->root = (struct wsmfs_node *)wsmfs_zalloc(sizeof(*wm->root));
	if (wm->root == NULL) {
		err = ENOMEM;
		goto fail;
	}
	wm->root->wm = wm;
	wm->root->nodeid = FUSE_ROOT_ID;
	wm->root->parent_id = FUSE_ROOT_ID;
	wm->root->ref = 1;
	wm->root->attr = ao.attr;
	wm->root->attr_expire = wsmfs_now_ns() + ttl_ns(wm, ao.attr_valid, ao.attr_valid_nsec);
	LIST_INSERT_HEAD(&wm->idhash[id_bucket(FUSE_ROOT_ID)], wm->root, id_link);
	wm->nnodes = 1;

	vfs_getnewfsid(mp);
	sfs = vfs_statfs(mp);
	wm->fsid = (uint32_t)sfs->f_fsid.val[0];
	(void)strlcpy(sfs->f_mntfromname, wm->is_fake ? "wsmfs-fake" : "wsm-fs-pci", sizeof(sfs->f_mntfromname));
	/* MNT_LOCAL: "local" volume for the privacy (TCC) checks; do NOT use VFS_TBLLOCALVOL (mount fails EFAULT). */
	vfs_setflags(mp, (uint64_t)(MNT_NOSUID | MNT_NODEV | MNT_LOCAL));   /* MNT_RDONLY comes from mount(2) flags */
	if (wm->has_ring && wsmfs_chan_notify_subscribe(wm->ch, wm_notify, wm) == 0) {
		wm->subscribed = 1;
	} else if (wm->has_ring) {
		wm->has_ring = 0;   /* no subscriber slot: fall back to host TTLs */
	}
	vfs_setfsprivate(mp, wm);
	WSMFS_LOG("mounted %s on %s (%s, owner %u:%u, ttl %d ms, invalidation ring %s)", sfs->f_mntfromname,
	    sfs->f_mntonname, vfs_isrdonly(mp) ? "read-only" : "read-write", wm->uid, wm->gid, wm->ttl_ms,
	    wm->has_ring ? "yes" : "no");
	return 0;

fail:
	wm_free(wm);
	return err;
}

static int
wsmfs_vfs_start(mount_t mp, int flags, vfs_context_t ctx)
{
	(void)mp; (void)flags; (void)ctx;
	return 0;
}

static int
wsmfs_vfs_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
	struct wsmfs_mount *wm = (struct wsmfs_mount *)vfs_fsprivate(mp);
	uint32_t i, nf = 0;
	int err;

	(void)ctx;
	if (wm == NULL) {
		return 0;
	}
	err = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (err != 0) {
		WSMFS_LOG("unmount: vflush: %d", err);
		return err;
	}
	lck_mtx_lock(wm->mtx);
	for (i = 0; i < WSMFS_HASH_SIZE; i++) {
		struct wsmfs_node *n;
		LIST_FOREACH(n, &wm->idhash[i], id_link) {
			if (n->vp != NULLVP || n->vbusy) {
				lck_mtx_unlock(wm->mtx);
				WSMFS_LOG("unmount: node %llu still has a vnode: EBUSY", (unsigned long long)n->nodeid);
				return EBUSY;
			}
		}
	}
	lck_mtx_unlock(wm->mtx);

	/* No vnode left, so no vnop can run: hand every lookup count back to the host. */
	lck_mtx_lock(wm->trim_mtx);
	for (i = 0; i < WSMFS_HASH_SIZE; i++) {
		struct wsmfs_node *n;
		LIST_FOREACH(n, &wm->idhash[i], id_link) {
			if (n == wm->root || n->nlookup == 0) {
				continue;
			}
			wm->forget_buf[nf].nodeid = n->nodeid;
			wm->forget_buf[nf].nlookup = n->nlookup;
			n->nlookup = 0;
			if (++nf == WSMFS_TRIM_BATCH) {
				(void)fuse_batch_forget(wm, wm->forget_buf, nf);
				nf = 0;
			}
		}
	}
	(void)fuse_batch_forget(wm, wm->forget_buf, nf);
	lck_mtx_unlock(wm->trim_mtx);

#if WSMFS_SELFTEST
	if (wm->is_fake) {
		/* the fake serves synchronously, so every FORGET has been applied by now */
		WSMFS_LOG("self-test: fake host lookups outstanding after unmount: %llu (must be 0)",
		    (unsigned long long)wsmfs_fake_outstanding_lookups());
	}
#endif
	vfs_setfsprivate(mp, NULL);
	WSMFS_LOG("unmounted (%u nodes freed)", wm->nnodes);
	wm_free(wm);
	return 0;
}

static int
wsmfs_vfs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
	struct wsmfs_mount *wm = (struct wsmfs_mount *)vfs_fsprivate(mp);

	(void)ctx;
	*vpp = NULLVP;
	if (wm == NULL) {
		return EIO;
	}
	return node_vget(wm->root, NULLVP, NULL, vpp);
}

static int
wsmfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, vfs_context_t ctx)
{
	struct wsmfs_mount *wm = (struct wsmfs_mount *)vfs_fsprivate(mp);
	struct fuse_kstatfs st;
	uint64_t now = wsmfs_now_ns();
	uint32_t bsize;
	int err = 0;

	if (wm == NULL) {
		return EIO;
	}
	lck_mtx_lock(wm->mtx);
	st = wm->statfs;
	lck_mtx_unlock(wm->mtx);
	if (now >= wm->statfs_expire) {
		struct fuse_statfs_out so;
		err = fuse_simple(wm, ctx, FUSE_STATFS, FUSE_ROOT_ID, NULL, 0, NULL, 0, &so, sizeof(so), sizeof(so), NULL);
		if (err == 0) {
			st = so.st;
			lck_mtx_lock(wm->mtx);
			wm->statfs = st;
			wm->statfs_expire = now + NS_PER_S;
			lck_mtx_unlock(wm->mtx);
		} else if (wm->statfs_expire == 0) {
			bzero(&st, sizeof(st));   /* never answered: report an empty volume rather than failing statfs */
		}
	}
	bsize = st.frsize ? st.frsize : (st.bsize ? st.bsize : 4096);

	VFSATTR_RETURN(fsap, f_bsize, bsize);
	VFSATTR_RETURN(fsap, f_iosize, (size_t)WSMFS_IOSIZE);
	VFSATTR_RETURN(fsap, f_blocks, st.blocks);
	VFSATTR_RETURN(fsap, f_bfree, st.bfree);
	VFSATTR_RETURN(fsap, f_bavail, st.bavail);
	VFSATTR_RETURN(fsap, f_bused, st.blocks >= st.bfree ? st.blocks - st.bfree : 0);
	VFSATTR_RETURN(fsap, f_files, st.files);
	VFSATTR_RETURN(fsap, f_ffree, st.ffree);
	VFSATTR_RETURN(fsap, f_create_time, wm->mount_time);
	VFSATTR_RETURN(fsap, f_modify_time, wm->mount_time);
	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *cap = &fsap->f_capabilities;
		bzero(cap, sizeof(*cap));
		/* NTFS underneath: case-insensitive, case-preserving; symlinks emulated by the host (WSMLNK1 files); no hard links */
		cap->capabilities[VOL_CAPABILITIES_FORMAT] = VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_2TB_FILESIZE;
		cap->valid[VOL_CAPABILITIES_FORMAT] = VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_JOURNAL_ACTIVE | VOL_CAP_FMT_PERSISTENTOBJECTIDS;
		cap->capabilities[VOL_CAPABILITIES_INTERFACES] = 0;
		cap->valid[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_SEARCHFS | VOL_CAP_INT_ATTRLIST |
		    VOL_CAP_INT_NFSEXPORT | VOL_CAP_INT_READDIRATTR | VOL_CAP_INT_EXCHANGEDATA | VOL_CAP_INT_COPYFILE |
		    VOL_CAP_INT_ALLOCATE | VOL_CAP_INT_VOL_RENAME | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK |
		    VOL_CAP_INT_EXTENDED_SECURITY | VOL_CAP_INT_USERACCESS | VOL_CAP_INT_MANLOCK |
		    VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_NAMEDSTREAMS;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name)) {
		(void)strlcpy(fsap->f_vol_name, wm->is_fake ? "wsmfs-fake" : "WSM", MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	return 0;
}

static int
wsmfs_vfs_sync(mount_t mp, int waitfor, vfs_context_t ctx)
{
	(void)mp; (void)waitfor; (void)ctx;
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* vnode operations: lookup                                                                                           */

static int
lookup_result_ro(struct componentname *cnp, vnode_t vp, vnode_t *vpp)
{
	if ((cnp->cn_flags & ISLASTCN) && (cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME) &&
	    vfs_isrdonly(vnode_mount(vp))) {
		vnode_put(vp);
		return EROFS;
	}
	*vpp = vp;
	return 0;
}

static int
wsmfs_vnop_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = NULLVP;
	struct componentname *cnp = ap->a_cnp;
	struct wsmfs_node *dn = VTON(dvp), *n;
	struct wsmfs_mount *wm;
	const char *name = cnp->cn_nameptr;
	uint32_t len = (uint32_t)cnp->cn_namelen, h;
	int islast = (cnp->cn_flags & ISLASTCN) != 0;
	int op = (int)cnp->cn_nameiop;
	struct fuse_entry_out eo;
	char nbuf[FUSE_NAME_MAX + 1];
	int err, changed;

	*ap->a_vpp = NULLVP;
	if (dn == NULL) {
		return EIO;
	}
	wm = dn->wm;
	wm_sync(wm);
	if (vnode_vtype(dvp) != VDIR) {
		return ENOTDIR;
	}
	if (cnp->cn_namelen <= 0 || len > FUSE_NAME_MAX) {
		return cnp->cn_namelen <= 0 ? EINVAL : ENAMETOOLONG;
	}

	if (len == 1 && name[0] == '.') {
		if (islast && op != LOOKUP && vfs_isrdonly(wm->mp)) {
			return EROFS;
		}
		err = vnode_get(dvp);
		if (err == 0) {
			*ap->a_vpp = dvp;
		}
		return err;
	}
	if ((cnp->cn_flags & ISDOTDOT) || (len == 2 && name[0] == '.' && name[1] == '.')) {
		struct wsmfs_node *p;
		if (dn == wm->root) {
			err = vnode_get(dvp);
			if (err == 0) {
				*ap->a_vpp = dvp;
			}
			return err;
		}
		lck_mtx_lock(wm->mtx);
		p = dn->pparent ? dn->pparent : node_find_locked(wm, dn->parent_id);
		if (p != NULL) {
			node_ref_locked(p);
		}
		lck_mtx_unlock(wm->mtx);
		if (p == NULL) {
			return ENOENT;
		}
		err = node_vget(p, NULLVP, NULL, &vp);
		node_rele(p);
		if (err == 0) {
			*ap->a_vpp = vp;
		}
		return err;
	}

	/* 1. VFS name cache (positive or negative) */
	err = cache_lookup(dvp, &vp, cnp);
	if (err == -1) {
		return lookup_result_ro(cnp, vp, ap->a_vpp);
	}
	if (err == ENOENT) {
		return (islast && (op == CREATE || op == RENAME)) ? (vfs_isrdonly(wm->mp) ? EROFS : EJUSTRETURN) : ENOENT;
	}

	if (mount_stale(wm)) {
		return EIO;
	}

	/* 2. our dentry table (filled by READDIRPLUS and earlier lookups) */
	h = name_hash(name, len);
	lck_mtx_lock(wm->mtx);
	n = dentry_find_locked(wm, dn->nodeid, name, len, h);
	if (n != NULL && (wsmfs_now_ns() >= n->entry_expire || n->dentry_dir_gen != dn->dir_gen)) {
		n = NULL;   /* expired: ask the host */
	}
	if (n != NULL) {
		node_ref_locked(n);
	}
	lck_mtx_unlock(wm->mtx);
	if (n != NULL) {
		wsmfs_vst.dentry_hit++;
		err = node_vget(n, dvp, cnp, &vp);
		node_rele(n);
		if (err) {
			return err;
		}
		return lookup_result_ro(cnp, vp, ap->a_vpp);
	}

	/* 3. FUSE LOOKUP */
	memcpy(nbuf, name, len);
	nbuf[len] = '\0';
	wsmfs_vst.fuse_lookup++;
	err = fuse_simple(wm, ap->a_context, FUSE_LOOKUP, dn->nodeid, nbuf, len + 1, NULL, 0, &eo, sizeof(eo), sizeof(eo),
	    NULL);
	if (err == 0 && eo.nodeid == 0) {
		err = ENOENT;   /* FUSE negative entry */
	}
	if (err == 0 && (eo.nodeid == FUSE_ROOT_ID || eo.attr.ino == 0)) {
		WSMFS_LOG("LOOKUP %s: host returned nodeid %llu ino %llu", nbuf, (unsigned long long)eo.nodeid,
		    (unsigned long long)eo.attr.ino);
		err = EIO;
	}
	if (err == ENOENT) {
		if (islast && (op == CREATE || op == RENAME)) {
			/* the caller is about to create it: EJUSTRETURN, and no negative entry */
			return vfs_isrdonly(wm->mp) ? EROFS : EJUSTRETURN;
		}
		if ((cnp->cn_flags & MAKEENTRY) && ttl_ns(wm, 1, 0) > 0) {
			cache_enter(dvp, NULLVP, cnp);
			wsmfs_vst.neg_enter++;
		}
		return ENOENT;
	}
	if (err) {
		return err;
	}

	lck_mtx_lock(wm->mtx);
	n = node_from_entry_locked(wm, dn, name, len, &eo, &changed);
	lck_mtx_unlock(wm->mtx);
	if (n == NULL) {
		struct fuse_forget_one f = { eo.nodeid, 1 };
		(void)fuse_batch_forget(wm, &f, 1);
		return ENOMEM;
	}
	err = node_vget(n, dvp, cnp, &vp);
	node_rele(n);
	wm_trim(wm);
	if (err) {
		return err;
	}
	if (changed && vnode_vtype(vp) == VREG) {
		(void)ubc_setsize(vp, (off_t)eo.attr.size);
	}
	return lookup_result_ro(cnp, vp, ap->a_vpp);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* attributes, access, pathconf, xattr                                                                                */

static int
wsmfs_vnop_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_mount *wm;
	struct fuse_attr a;
	struct timespec ts;
	int err;

	if (n == NULL) {
		return EIO;
	}
	wm = n->wm;
	wm_sync(wm);
	err = node_getattr(n, vp, ap->a_context, 0, &a);
	if (err) {
		return err;
	}
	VATTR_RETURN(vap, va_type, vnode_vtype(vp));
	VATTR_RETURN(vap, va_mode, (mode_t)(a.mode & 07777));
	VATTR_RETURN(vap, va_nlink, (uint64_t)(a.nlink ? a.nlink : 1));
	VATTR_RETURN(vap, va_uid, wm->uid);
	VATTR_RETURN(vap, va_gid, wm->gid);
	VATTR_RETURN(vap, va_fsid, wm->fsid);
	VATTR_RETURN(vap, va_fileid, n->nodeid);
	VATTR_RETURN(vap, va_parentid, n->parent_id);
	VATTR_RETURN(vap, va_data_size, a.size);
	VATTR_RETURN(vap, va_total_size, a.size);
	VATTR_RETURN(vap, va_data_alloc, a.blocks * 512ULL);
	VATTR_RETURN(vap, va_total_alloc, a.blocks * 512ULL);
	VATTR_RETURN(vap, va_iosize, WSMFS_IOSIZE);
	VATTR_RETURN(vap, va_flags, 0U);
	VATTR_RETURN(vap, va_rdev, (dev_t)0);
	VATTR_RETURN(vap, va_gen, 0U);
	VATTR_RETURN(vap, va_filerev, 0ULL);
	ts.tv_sec = (time_t)a.atime; ts.tv_nsec = a.atimensec;
	VATTR_RETURN(vap, va_access_time, ts);
	ts.tv_sec = (time_t)a.mtime; ts.tv_nsec = a.mtimensec;
	VATTR_RETURN(vap, va_modify_time, ts);
	VATTR_RETURN(vap, va_create_time, ts);
	ts.tv_sec = (time_t)a.ctime; ts.tv_nsec = a.ctimensec;
	VATTR_RETURN(vap, va_change_time, ts);
	return 0;
}

static int
wsmfs_vnop_access(struct vnop_access_args *ap)
{
	if (((uint32_t)ap->a_action & (uint32_t)KAUTH_VNODE_WRITE_RIGHTS) && vfs_isrdonly(vnode_mount(ap->a_vp))) {
		return EROFS;
	}
	return 0;
}

static int
wsmfs_vnop_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:          *ap->a_retval = 1; return 0;
	case _PC_NAME_MAX:          *ap->a_retval = FUSE_NAME_MAX; return 0;
	case _PC_PATH_MAX:          *ap->a_retval = MAXPATHLEN; return 0;
	case _PC_PIPE_BUF:          *ap->a_retval = PIPE_BUF; return 0;
	case _PC_CHOWN_RESTRICTED:  *ap->a_retval = 200112; return 0;
	case _PC_NO_TRUNC:          *ap->a_retval = 200112; return 0;
	case _PC_CASE_SENSITIVE:    *ap->a_retval = 0; return 0;
	case _PC_CASE_PRESERVING:   *ap->a_retval = 1; return 0;
	case _PC_FILESIZEBITS:      *ap->a_retval = 64; return 0;
	default:                    return EINVAL;
	}
}

/*
 * The host keeps no extended attributes.
 * Default (no -o xattr): nothing is stored on the host. getxattr: ENOATTR, listxattr: empty, removexattr: ENOATTR,
 *   setxattr: vfs.wsmfs.noxattr_set_errno (0 = accept and discard, so cp -p / cp -R / rsync / git copy files that
 *   carry xattrs without complaints; EPERM = refuse). Never ENOTSUP: that makes the VFS create "._" files.
 * -o xattr: ENOTSUP from all four ops, so the VFS keeps xattrs in AppleDouble "._name" files (as on FAT/SMB).
 */
static int
wsmfs_xattr_mode(vnode_t vp)
{
	struct wsmfs_node *n = VTON(vp);
	return (n != NULL && n->wm->noxattr) ? 1 : 0;
}

static int
wsmfs_vnop_getxattr(struct vnop_getxattr_args *ap)
{
	return wsmfs_xattr_mode(ap->a_vp) ? ENOATTR : ENOTSUP;
}

static int
wsmfs_vnop_listxattr(struct vnop_listxattr_args *ap)
{
	if (!wsmfs_xattr_mode(ap->a_vp)) {
		return ENOTSUP;
	}
	if (ap->a_size != NULL) {
		*ap->a_size = 0;
	}
	return 0;
}

static int
wsmfs_vnop_setxattr(struct vnop_setxattr_args *ap)
{
	if (vfs_isrdonly(vnode_mount(ap->a_vp))) {
		return EROFS;
	}
	return wsmfs_xattr_mode(ap->a_vp) ? wsmfs_noxattr_set_errno : ENOTSUP;
}

static int
wsmfs_vnop_removexattr(struct vnop_removexattr_args *ap)
{
	if (vfs_isrdonly(vnode_mount(ap->a_vp))) {
		return EROFS;
	}
	return wsmfs_xattr_mode(ap->a_vp) ? ENOATTR : ENOTSUP;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* open / close / file handles                                                                                        */

static void
chunk_drop(struct wsmfs_rchunk *c, int wasted)
{
	if (c->s != NULL) {
		if (wasted && c->state == 1) {
			wsmfs_vst.ra_wasted++;
		}
		wsmfs_slot_put(c->s);   /* in flight -> orphan, reaped when the host is done */
		(void)__atomic_sub_fetch(&wsmfs_held, 1, __ATOMIC_ACQ_REL);
	}
	bzero(c, sizeof(*c));
}

static void
dirbuf_free(struct wsmfs_dirbuf *db)
{
	if (db == NULL) {
		return;
	}
	wsmfs_free(db->buf, db->len);
	wsmfs_free(db->pos, db->n * sizeof(*db->pos));
	wsmfs_free(db->offs, db->n * sizeof(*db->offs));
	wsmfs_free(db, sizeof(*db));
}

enum { FH_RD = 0, FH_DIR = 1, FH_WR = 2 };

static uint64_t *
fh_slot(struct wsmfs_nio *io, int kind)
{
	return kind == FH_DIR ? &io->fh_dir : (kind == FH_WR ? &io->fh_wr : &io->fh_rd);
}

/* Open a FUSE handle of `kind` unless one exists. io->mtx held. */
static int
ensure_fh(struct wsmfs_node *n, struct wsmfs_nio *io, int kind, vfs_context_t ctx)
{
	struct fuse_open_in oi;
	struct fuse_open_out oo;
	int err;

	if (*fh_slot(io, kind) != 0) {
		return 0;
	}
	bzero(&oi, sizeof(oi));
	oi.flags = kind == FH_WR ? FUSE_O_RDWR : FUSE_O_RDONLY;
	err = fuse_simple(n->wm, ctx, kind == FH_DIR ? FUSE_OPENDIR : FUSE_OPEN, n->nodeid, &oi, sizeof(oi), NULL, 0,
	    &oo, sizeof(oo), sizeof(oo), NULL);
	if (err) {
		return err;
	}
	if (oo.fh == 0) {
		/* we use 0 as "no handle"; the Windows server never hands out 0 */
		WSMFS_LOG("OPEN%s node %llu: host returned fh 0", kind == FH_DIR ? "DIR" : "", (unsigned long long)n->nodeid);
		(void)fuse_release(n->wm, n->nodeid, 0, kind == FH_DIR, 0);
		return EIO;
	}
	*fh_slot(io, kind) = oo.fh;
	if (kind == FH_DIR) {
		io->fh_dir_ns = wsmfs_now_ns();
		io->dir_dirty = 0;
	}
	return 0;
}

static void
release_fh(struct wsmfs_node *n, struct wsmfs_nio *io, int kind, int nowait)
{
	uint64_t fh = *fh_slot(io, kind);
	if (fh == 0) {
		return;
	}
	*fh_slot(io, kind) = 0;
	if (kind == FH_DIR) {
		dirbuf_free(io->db);
		io->db = NULL;
	}
	(void)fuse_release(n->wm, n->nodeid, fh, kind == FH_DIR, nowait);
}

static int
wsmfs_vnop_open(struct vnop_open_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_nio *io;
	enum vtype t = vnode_vtype(vp);
	int err = 0;

	if (n == NULL || n->io == NULL) {
		return EIO;
	}
	io = n->io;
	if (t != VREG && t != VDIR) {
		return ENOTSUP;
	}
	if ((ap->a_mode & (FWRITE | O_TRUNC | O_APPEND)) && vfs_isrdonly(n->wm->mp)) {
		return EROFS;
	}
	wm_sync(n->wm);
	lck_mtx_lock(io->mtx);
	if (t == VREG) {
		int wr = (ap->a_mode & FWRITE) != 0;
		err = ensure_fh(n, io, wr ? FH_WR : FH_RD, ap->a_context);
		if (err == 0) {
			if (io->open_rd + io->open_wr == 0) {
				/* close-to-open consistency: nothing cached from an earlier open survives */
				chunk_drop(&io->cur, 0);
				chunk_drop(&io->ra, 1);
				io->seq_next = 0;
			}
			if (wr) {
				io->open_wr++;
			} else {
				io->open_rd++;
			}
		}
	} else {
		io->open_dir++;
	}
	lck_mtx_unlock(io->mtx);
	return err;
}

static int
wsmfs_vnop_close(struct vnop_close_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_nio *io;

	if (n == NULL || n->io == NULL) {
		return 0;
	}
	io = n->io;
	lck_mtx_lock(io->mtx);
	if (vnode_vtype(vp) == VREG) {
		if ((ap->a_fflag & FWRITE) && io->open_wr > 0) {
			if (--io->open_wr == 0) {
				release_fh(n, io, FH_WR, 0);
			}
		} else if (io->open_rd > 0) {
			if (--io->open_rd == 0) {
				release_fh(n, io, FH_RD, 0);
			}
		}
		if (io->open_rd + io->open_wr == 0) {
			chunk_drop(&io->cur, 0);
			chunk_drop(&io->ra, 1);
		}
	} else if (vnode_vtype(vp) == VDIR) {
		if (io->open_dir > 0 && --io->open_dir == 0) {
			release_fh(n, io, FH_DIR, 0);
		}
	}
	lck_mtx_unlock(io->mtx);
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* read                                                                                                               */

/* Start a FUSE READ of `size` bytes at `off` into a new slot (c must be empty). io->mtx held. */
static int
read_issue(struct wsmfs_node *n, struct wsmfs_nio *io, off_t off, uint32_t size, vfs_context_t ctx,
    struct wsmfs_rchunk *c, int nowait)
{
	struct wsmfs_mount *wm = n->wm;
	struct fuse_in_header h;
	struct fuse_read_in ri;
	struct wsmfs_slot *s;
	uint8_t *rq;
	size_t cap;
	int err;

	if (mount_stale(wm)) {
		return EIO;
	}
	err = wsmfs_slot_get(wm->ch, nowait ? WSMFS_SLOT_NOWAIT : 0, &s);
	if (err) {
		return err;
	}
	(void)__atomic_add_fetch(&wsmfs_held, 1, __ATOMIC_ACQ_REL);
	bzero(&ri, sizeof(ri));
	ri.fh = io->fh_rd ? io->fh_rd : io->fh_wr;
	ri.offset = (uint64_t)off;
	ri.size = size;
	fuse_fill_hdr(wm, &h, FUSE_READ, n->nodeid, sizeof(ri), ctx);
	rq = (uint8_t *)wsmfs_slot_req(s, &cap);
	memcpy(rq, &h, sizeof(h));
	memcpy(rq + sizeof(h), &ri, sizeof(ri));
	c->s = s;
	c->state = 1;
	c->off = off;
	c->req = size;
	c->len = 0;
	c->unique = h.unique;
	c->data = NULL;
	lck_mtx_lock(wm->mtx);
	c->data_gen = n->data_gen;
	lck_mtx_unlock(wm->mtx);
	err = wsmfs_slot_submit(s, sizeof(h) + sizeof(ri), sizeof(struct fuse_out_header) + size, h.unique);
	if (err) {
		chunk_drop(c, 0);
		return err;
	}
	wsmfs_vst.fuse_read++;
	return 0;
}

static int
read_finish(struct wsmfs_rchunk *c)
{
	const uint8_t *rsp = NULL, *pl = NULL;
	size_t rl = 0, plen = 0;
	int err;

	if (c->state == 2) {
		return 0;
	}
	err = wsmfs_slot_wait(c->s, &rsp, &rl);
	if (err == 0) {
		err = fuse_check_reply(rsp, rl, c->unique, &pl, &plen);
	}
	if (err == 0 && plen > c->req) {
		WSMFS_LOG("READ: host returned %lu bytes for a %u-byte request", (unsigned long)plen, c->req);
		err = EIO;
	}
	if (err) {
		chunk_drop(c, 0);
		return err;
	}
	c->data = pl;
	c->len = (uint32_t)plen;
	c->state = 2;
	return 0;
}

static void
maybe_readahead(struct wsmfs_node *n, struct wsmfs_nio *io, vfs_context_t ctx)
{
	off_t next;
	uint64_t size;

	if (!wsmfs_ra_enable || io->ra.state != 0 || io->cur.state != 2 || io->cur.len < io->cur.req) {
		return;
	}
	if (__atomic_load_n(&wsmfs_held, __ATOMIC_ACQUIRE) >= wsmfs_max_held) {
		return;
	}
	next = io->cur.off + io->cur.len;
	lck_mtx_lock(n->wm->mtx);
	size = n->attr.size;
	lck_mtx_unlock(n->wm->mtx);
	if ((uint64_t)next >= size) {
		return;
	}
	if (read_issue(n, io, next, n->wm->max_read, ctx, &io->ra, 1) == 0) {
		wsmfs_vst.ra_issued++;
	}
}

static int
wsmfs_vnop_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_nio *io;
	uint32_t gen;
	int err = 0;

	if (n == NULL || n->io == NULL) {
		return EIO;
	}
	io = n->io;
	if (vnode_vtype(vp) == VDIR) {
		return EISDIR;
	}
	if (vnode_vtype(vp) != VREG) {
		return EPERM;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(uio) <= 0) {
		return 0;
	}
	wm_sync(n->wm);
	if (ubc_pages_resident(vp)) {
		/* dirty mmap'ed pages must reach the host before read(2) bypasses the page cache (before io->mtx) */
		(void)ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}

	lck_mtx_lock(io->mtx);
	if (io->fh_rd == 0 && io->fh_wr == 0) {
		err = ensure_fh(n, io, FH_RD, ap->a_context);   /* read without open (rare): lazy, released at inactive */
	}
	lck_mtx_lock(n->wm->mtx);
	gen = n->data_gen;
	lck_mtx_unlock(n->wm->mtx);
	if (io->cur.state == 2 && io->cur.data_gen != gen) {
		chunk_drop(&io->cur, 0);
	}
	if (io->ra.state != 0 && io->ra.data_gen != gen) {
		chunk_drop(&io->ra, 1);
	}

	while (err == 0 && uio_resid(uio) > 0) {
		off_t off = uio_offset(uio);
		user_ssize_t resid = uio_resid(uio);
		struct wsmfs_rchunk *c = &io->cur;

		if (c->state == 2 && off >= c->off && off < c->off + (off_t)c->len) {
			uint32_t k = (uint32_t)(c->off + (off_t)c->len - off);
			if ((user_ssize_t)k > resid) {
				k = (uint32_t)resid;
			}
			wsmfs_vst.cache_hit++;
			err = uiomove((const char *)(c->data + (off - c->off)), (int)k, uio);
			if (err == 0 && uio_offset(uio) == c->off + (off_t)c->len) {
				maybe_readahead(n, io, ap->a_context);
			}
			continue;
		}
		if (c->state == 2 && off == c->off + (off_t)c->len && c->len < c->req) {
			break;   /* the host said EOF here */
		}
		if (io->ra.state != 0 && io->ra.off == off) {
			chunk_drop(&io->cur, 0);
			io->cur = io->ra;
			bzero(&io->ra, sizeof(io->ra));
			err = read_finish(&io->cur);
			if (err) {
				break;
			}
			wsmfs_vst.ra_hit++;
			if (io->cur.len == 0) {
				break;
			}
			maybe_readahead(n, io, ap->a_context);
			continue;
		}
		/* miss */
		{
			int seq = (off == io->seq_next) || (off == 0);
			uint32_t size = n->wm->max_read;
			chunk_drop(&io->cur, 0);
			chunk_drop(&io->ra, 1);
			if (!seq && resid < (user_ssize_t)size) {
				uint64_t want = ((uint64_t)resid + 65535) & ~65535ULL;
				size = (uint32_t)(want < 131072 ? 131072 : want);
				if (size > n->wm->max_read) {
					size = n->wm->max_read;
				}
			}
			err = read_issue(n, io, off, size, ap->a_context, &io->cur, 0);
			if (err == 0) {
				err = read_finish(&io->cur);
			}
			if (err || io->cur.len == 0) {
				break;
			}
			if (seq) {
				maybe_readahead(n, io, ap->a_context);
			}
		}
	}
	io->seq_next = uio_offset(uio);
	if (__atomic_load_n(&wsmfs_held, __ATOMIC_ACQUIRE) > wsmfs_max_held) {
		chunk_drop(&io->cur, 0);   /* over budget: do not keep the chunk */
	}
	lck_mtx_unlock(io->mtx);
	return err;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* readdir                                                                                                            */

/*
 * Fetch one READDIRPLUS chunk at FUSE offset foff, validate every record against the buffer, prime the node /
 * attribute / dentry caches, and keep a copy indexed by entry. io->mtx held.
 */
static int
readdir_fetch(struct wsmfs_node *dn, struct wsmfs_nio *io, uint64_t foff, vfs_context_t ctx)
{
	struct wsmfs_mount *wm = dn->wm;
	struct fuse_in_header h;
	struct fuse_read_in ri;
	struct wsmfs_slot *s;
	struct wsmfs_dirbuf *db = NULL;
	const uint8_t *rsp = NULL, *pl = NULL;
	size_t rl = 0, plen = 0, p = 0, cap;
	uint32_t want = (uint32_t)wsmfs_readdir_bytes, i, maxn;
	uint64_t prev_off = foff;
	uint8_t *rq;
	int err;

	if (want < 4096) {
		want = 4096;
	}
	if (want > WSMFS_MAX_IO) {
		want = WSMFS_MAX_IO;
	}
	dirbuf_free(io->db);
	io->db = NULL;
	if (mount_stale(wm)) {
		return EIO;
	}
	err = wsmfs_slot_get(wm->ch, 0, &s);
	if (err) {
		return err;
	}
	bzero(&ri, sizeof(ri));
	ri.fh = io->fh_dir;
	ri.offset = foff;
	ri.size = want;
	fuse_fill_hdr(wm, &h, FUSE_READDIRPLUS, dn->nodeid, sizeof(ri), ctx);
	rq = (uint8_t *)wsmfs_slot_req(s, &cap);
	memcpy(rq, &h, sizeof(h));
	memcpy(rq + sizeof(h), &ri, sizeof(ri));
	wsmfs_vst.readdirplus++;
	err = wsmfs_slot_submit(s, sizeof(h) + sizeof(ri), sizeof(struct fuse_out_header) + want, h.unique);
	if (err == 0) {
		err = wsmfs_slot_wait(s, &rsp, &rl);
	}
	if (err == 0) {
		err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
	}
	if (err == 0 && plen > want) {
		err = EIO;
	}
	if (err) {
		goto out;
	}

	/* pass 1: validate and count */
	maxn = 0;
	for (p = 0; p < plen;) {
		struct fuse_dirent d;
		size_t rec;
		if (plen - p < sizeof(struct fuse_entry_out) + sizeof(d)) {
			err = EIO;
			break;
		}
		memcpy(&d, pl + p + sizeof(struct fuse_entry_out), sizeof(d));
		if (d.namelen == 0 || d.namelen > FUSE_NAME_MAX) {
			err = EIO;
			break;
		}
		rec = sizeof(struct fuse_entry_out) + FUSE_DIRENT_ALIGN(sizeof(d) + d.namelen);
		if (rec > plen - p || d.off <= prev_off) {
			err = EIO;
			break;
		}
		{
			const char *nm = (const char *)(pl + p + sizeof(struct fuse_entry_out) + sizeof(d));
			for (i = 0; i < d.namelen; i++) {
				if (nm[i] == '/' || nm[i] == '\0') {
					err = EIO;
					break;
				}
			}
		}
		if (err) {
			break;
		}
		prev_off = d.off;
		maxn++;
		p += rec;
	}
	if (err) {
		WSMFS_LOG("READDIRPLUS node %llu: malformed reply at byte %lu of %lu", (unsigned long long)dn->nodeid,
		    (unsigned long)p, (unsigned long)plen);
		goto out;
	}

	db = (struct wsmfs_dirbuf *)wsmfs_zalloc(sizeof(*db));
	if (db == NULL) {
		err = ENOMEM;
		goto out;
	}
	db->start = foff;
	db->eof = (plen + 1024 <= want);   /* the host stops early only when it ran out of entries */
	if (maxn > 0) {
		db->buf = (uint8_t *)wsmfs_zalloc(plen);
		db->pos = (uint32_t *)wsmfs_zalloc(maxn * sizeof(*db->pos));
		db->offs = (uint64_t *)wsmfs_zalloc(maxn * sizeof(*db->offs));
		if (db->buf == NULL || db->pos == NULL || db->offs == NULL) {
			wsmfs_free(db->buf, plen);
			wsmfs_free(db->pos, maxn * sizeof(*db->pos));
			wsmfs_free(db->offs, maxn * sizeof(*db->offs));
			wsmfs_free(db, sizeof(*db));
			db = NULL;
			err = ENOMEM;
			goto out;
		}
		memcpy(db->buf, pl, plen);
		db->len = plen;
	}

	/* pass 2: index + prime caches (each entry with a nodeid counted one lookup on the host) */
	lck_mtx_lock(wm->mtx);
	for (p = 0, i = 0; i < maxn; i++) {
		struct fuse_entry_out e;
		struct fuse_dirent d;
		const char *nm;
		size_t rec;

		memcpy(&e, db->buf + p, sizeof(e));
		memcpy(&d, db->buf + p + sizeof(e), sizeof(d));
		nm = (const char *)(db->buf + p + sizeof(e) + sizeof(d));
		rec = sizeof(e) + FUSE_DIRENT_ALIGN(sizeof(d) + d.namelen);
		db->pos[i] = (uint32_t)p;
		db->offs[i] = d.off;
		db->n = i + 1;
		if (e.nodeid != 0 && e.nodeid != FUSE_ROOT_ID &&
		    !((d.namelen == 1 && nm[0] == '.') || (d.namelen == 2 && nm[0] == '.' && nm[1] == '.'))) {
			int changed;
			struct wsmfs_node *n = node_from_entry_locked(wm, dn, nm, d.namelen, &e, &changed);
			if (n != NULL) {
				node_rele_locked(n);
			} else {
				/* out of memory: give the lookup back right away (rare) */
				struct fuse_forget_one f = { e.nodeid, 1 };
				lck_mtx_unlock(wm->mtx);
				(void)fuse_batch_forget(wm, &f, 1);
				lck_mtx_lock(wm->mtx);
			}
			wsmfs_vst.rd_entries++;
		}
		p += rec;
	}
	lck_mtx_unlock(wm->mtx);
	io->db = db;
	wm_trim(wm);
out:
	wsmfs_slot_put(s);
	return err;
}

static int
emit_dirent(uio_t uio, uint64_t ino, uint8_t type, const char *name, uint32_t namlen)
{
	struct dirent de;
	size_t reclen = (__builtin_offsetof(struct dirent, d_name) + namlen + 1 + 3) & ~(size_t)3;

	if (namlen >= sizeof(de.d_name) || reclen > sizeof(de)) {
		return ENAMETOOLONG;
	}
	if (uio_resid(uio) < (user_ssize_t)reclen) {
		return -1;   /* no room */
	}
	bzero(&de, reclen);
	de.d_ino = (uint32_t)ino;
	de.d_reclen = (uint16_t)reclen;
	de.d_type = type;
	de.d_namlen = (uint8_t)namlen;
	memcpy(de.d_name, name, namlen);
	return uiomove((const char *)&de, (int)reclen, uio);
}

/*
 * Directory cookies (uio offset): 0 = ".", 1 = "..", c >= 2 = FUSE offset c - 2 (READDIRPLUS offsets: entry i has
 * off = i + 1 on our host). A listing that starts at cookie <= 2 with an OPENDIR snapshot older than 1 s re-opens
 * the directory so it sees host changes.
 */
static int
wsmfs_vnop_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct wsmfs_node *dn = VTON(vp);
	struct wsmfs_nio *io;
	off_t cookie;
	int count = 0, eof = 0, err = 0, r;

	if (ap->a_eofflag) *ap->a_eofflag = 0;
	if (ap->a_numdirent) *ap->a_numdirent = 0;
	if (dn == NULL || dn->io == NULL) {
		return EIO;
	}
	io = dn->io;
	if (vnode_vtype(vp) != VDIR) {
		return ENOTDIR;
	}
	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;   /* not advertised (no VFS_TBLREADDIR_EXTENDED) */
	}
	cookie = uio_offset(uio);
	if (cookie < 0) {
		return EINVAL;
	}

	wm_sync(dn->wm);
	lck_mtx_lock(io->mtx);
	if (cookie <= 2 && io->fh_dir != 0 && (io->dir_dirty || wsmfs_now_ns() - io->fh_dir_ns > NS_PER_S)) {
		release_fh(dn, io, FH_DIR, 0);
	}
	err = ensure_fh(dn, io, FH_DIR, ap->a_context);

	if (err == 0 && cookie == 0) {
		r = emit_dirent(uio, dn->nodeid, DT_DIR, ".", 1);
		if (r == 0) { cookie = 1; count++; } else if (r > 0) err = r;
	}
	if (err == 0 && cookie == 1 && count >= 0) {
		r = emit_dirent(uio, dn->parent_id, DT_DIR, "..", 2);
		if (r == 0) { cookie = 2; count++; } else if (r > 0) err = r;
	}
	while (err == 0 && cookie >= 2) {
		uint64_t foff = (uint64_t)cookie - 2;
		struct wsmfs_dirbuf *db = io->db;
		uint32_t i = 0;
		int full = 0;

		/* find the entry that starts at foff in the cached chunk */
		if (db != NULL) {
			if (foff == db->start) {
				i = 0;
			} else {
				for (i = 0; i < db->n && db->offs[i] != foff; i++) {
				}
				i = (i < db->n) ? i + 1 : UINT32_MAX;
			}
			if (i != UINT32_MAX && i >= db->n) {
				if (db->eof) {
					eof = 1;
					break;
				}
				db = NULL;   /* consumed: fetch the next chunk */
			} else if (i == UINT32_MAX) {
				db = NULL;
			}
		}
		if (db == NULL) {
			err = readdir_fetch(dn, io, foff, ap->a_context);
			if (err) {
				break;
			}
			db = io->db;
			if (db == NULL || db->n == 0) {
				eof = 1;
				break;
			}
			i = 0;
		}
		for (; i < db->n; i++) {
			struct fuse_entry_out e;
			struct fuse_dirent d;
			const uint8_t *rp = db->buf + db->pos[i];
			uint8_t type;

			memcpy(&e, rp, sizeof(e));
			memcpy(&d, rp + sizeof(e), sizeof(d));
			type = (uint8_t)d.type;
			if (type == DT_UNKNOWN) {
				enum vtype vt = vtype_of_mode(e.attr.mode);
				type = vt == VDIR ? DT_DIR : (vt == VLNK ? DT_LNK : DT_REG);
			}
			r = emit_dirent(uio, e.nodeid ? e.nodeid : d.ino, type, (const char *)(rp + sizeof(e) + sizeof(d)),
			    d.namelen);
			if (r < 0) {
				full = 1;
				break;
			}
			if (r > 0) {
				err = r;
				break;
			}
			cookie = (off_t)db->offs[i] + 2;
			count++;
		}
		if (full || err) {
			break;
		}
		if (db->eof) {
			eof = 1;
			break;
		}
	}
	uio_setoffset(uio, cookie);   /* uiomove advanced it by bytes; the cookie is what we resume from */
	lck_mtx_unlock(io->mtx);

	if (err == 0 && count == 0 && !eof) {
		err = EINVAL;   /* buffer too small for one entry */
	}
	if (ap->a_eofflag) *ap->a_eofflag = eof;
	if (ap->a_numdirent) *ap->a_numdirent = count;
	return err;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* M4: write-through mutations                                                                                        */

/* We changed directory dn: its cached mtime is stale (refetch without treating it as a host-side change, which
 * would purge every cached child) and an open listing must be re-read. */
static void
dir_modified(struct wsmfs_node *dn)
{
	lck_mtx_lock(dn->wm->mtx);
	dn->attr_expire = 0;
	lck_mtx_unlock(dn->wm->mtx);
	if (dn->io != NULL) {
		dn->io->dir_dirty = 1;
	}
}

static int
name_arg(struct componentname *cnp, char *buf, size_t cap, uint32_t *len)
{
	if (cnp->cn_namelen <= 0 || (size_t)cnp->cn_namelen > FUSE_NAME_MAX || (size_t)cnp->cn_namelen + 1 > cap) {
		return cnp->cn_namelen <= 0 ? EINVAL : ENAMETOOLONG;
	}
	memcpy(buf, cnp->cn_nameptr, (size_t)cnp->cn_namelen);
	buf[cnp->cn_namelen] = '\0';
	*len = (uint32_t)cnp->cn_namelen;
	return 0;
}

/* Turn an entry reply of CREATE/MKDIR into a vnode. On failure the host lookup is given back. */
static int
entry_to_vnode(struct wsmfs_node *dn, vnode_t dvp, struct componentname *cnp, const char *name, uint32_t len,
    const struct fuse_entry_out *e, uint32_t want_mode, vnode_t *vpp)
{
	struct wsmfs_mount *wm = dn->wm;
	struct wsmfs_node *n;
	int changed, err;

	if (e->nodeid == 0 || e->nodeid == FUSE_ROOT_ID || (e->attr.mode & FUSE_S_IFMT) != want_mode) {
		WSMFS_LOG("create/mkdir %s: bad entry (nodeid %llu mode 0%o)", name, (unsigned long long)e->nodeid,
		    e->attr.mode);
		return EIO;
	}
	lck_mtx_lock(wm->mtx);
	n = node_from_entry_locked(wm, dn, name, len, e, &changed);
	lck_mtx_unlock(wm->mtx);
	if (n == NULL) {
		struct fuse_forget_one f = { e->nodeid, 1 };
		(void)fuse_batch_forget(wm, &f, 1);
		return ENOMEM;
	}
	err = node_vget(n, dvp, cnp, vpp);
	node_rele(n);
	return err;
}

static int
wsmfs_vnop_create(struct vnop_create_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = NULLVP;
	struct wsmfs_node *dn = VTON(dvp);
	struct vnode_attr *vap = ap->a_vap;
	struct fuse_create_in ci;
	struct {
		struct fuse_entry_out e;
		struct fuse_open_out o;
	} __attribute__((packed)) out;
	char nbuf[FUSE_NAME_MAX + 1];
	uint32_t len;
	int err;

	*ap->a_vpp = NULLVP;
	if (dn == NULL) {
		return EIO;
	}
	if (vfs_isrdonly(dn->wm->mp)) {
		return EROFS;
	}
	if (VATTR_IS_ACTIVE(vap, va_type) && vap->va_type != VREG) {
		return ENOTSUP;   /* no fifos/sockets/devices on the host */
	}
	err = name_arg(ap->a_cnp, nbuf, sizeof(nbuf), &len);
	if (err) {
		return err;
	}
	bzero(&ci, sizeof(ci));
	ci.flags = 0102 | ((vap->va_vaflags & VA_EXCLUSIVE) ? 0200 : 0);   /* Linux O_RDWR|O_CREAT [|O_EXCL] */
	ci.mode = FUSE_S_IFREG | (VATTR_IS_ACTIVE(vap, va_mode) ? (vap->va_mode & 07777) : 0644);
	err = fuse_simple(dn->wm, ap->a_context, FUSE_CREATE, dn->nodeid, &ci, sizeof(ci), nbuf, len + 1, &out,
	    sizeof(out), sizeof(out), NULL);
	if (err) {
		return err;
	}
	cache_purge_negatives(dvp);
	dir_modified(dn);
	err = entry_to_vnode(dn, dvp, ap->a_cnp, nbuf, len, &out.e, FUSE_S_IFREG, &vp);
	if (err == 0) {
		lck_mtx_lock(dn->wm->mtx);
		VTON(vp)->local_mod_ns = wsmfs_now_ns();
		lck_mtx_unlock(dn->wm->mtx);
	}
	if (err) {
		(void)fuse_release(dn->wm, out.e.nodeid, out.o.fh, 0, 0);
		return err;
	}
	/* Keep the handle CREATE opened (O_RDWR): the VNOP_OPEN that follows reuses it instead of a second OPEN. */
	{
		struct wsmfs_node *n = VTON(vp);
		struct wsmfs_nio *io = n->io;
		lck_mtx_lock(io->mtx);
		if (io->fh_wr == 0 && out.o.fh != 0) {
			io->fh_wr = out.o.fh;
			out.o.fh = 0;
		}
		lck_mtx_unlock(io->mtx);
		if (out.o.fh != 0) {
			(void)fuse_release(dn->wm, n->nodeid, out.o.fh, 0, 0);
		}
	}
	*ap->a_vpp = vp;
	return 0;
}

static int
wsmfs_vnop_mkdir(struct vnop_mkdir_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = NULLVP;
	struct wsmfs_node *dn = VTON(dvp);
	struct vnode_attr *vap = ap->a_vap;
	struct fuse_mkdir_in mi;
	struct fuse_entry_out e;
	char nbuf[FUSE_NAME_MAX + 1];
	uint32_t len;
	int err;

	*ap->a_vpp = NULLVP;
	if (dn == NULL) {
		return EIO;
	}
	if (vfs_isrdonly(dn->wm->mp)) {
		return EROFS;
	}
	err = name_arg(ap->a_cnp, nbuf, sizeof(nbuf), &len);
	if (err) {
		return err;
	}
	bzero(&mi, sizeof(mi));
	mi.mode = FUSE_S_IFDIR | (VATTR_IS_ACTIVE(vap, va_mode) ? (vap->va_mode & 07777) : 0755);
	err = fuse_simple(dn->wm, ap->a_context, FUSE_MKDIR, dn->nodeid, &mi, sizeof(mi), nbuf, len + 1, &e, sizeof(e),
	    sizeof(e), NULL);
	if (err) {
		return err;
	}
	cache_purge_negatives(dvp);
	dir_modified(dn);
	err = entry_to_vnode(dn, dvp, ap->a_cnp, nbuf, len, &e, FUSE_S_IFDIR, &vp);
	if (err == 0) {
		*ap->a_vpp = vp;
	}
	return err;
}

/* After UNLINK/RMDIR: forget the name (the node keeps its lookup count until it is trimmed). */
static void
name_gone(struct wsmfs_node *dn, vnode_t vp)
{
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_mount *wm = dn->wm;

	cache_purge(vp);
	if (n != NULL) {
		lck_mtx_lock(wm->mtx);
		if (n->name != NULL && n->parent_id == dn->nodeid) {
			dentry_unhash_locked(n);
		}
		n->attr_expire = 0;
		lck_mtx_unlock(wm->mtx);
	}
	dir_modified(dn);
}

/* Symlinks: the host stores them as WSMLNK1 files and reports S_IFLNK; READLINK returns the raw target (no NUL). */
static int
wsmfs_vnop_readlink(struct vnop_readlink_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_nio *io;
	char *buf = NULL;
	size_t len = 0;
	uint32_t gen;
	int err = 0;

	if (n == NULL || n->io == NULL) {
		return EIO;
	}
	if (vnode_vtype(vp) != VLNK) {
		return EINVAL;
	}
	io = n->io;
	wm_sync(n->wm);
	lck_mtx_lock(n->wm->mtx);
	gen = n->data_gen;
	lck_mtx_unlock(n->wm->mtx);

	lck_mtx_lock(io->mtx);
	if (io->link == NULL || io->link_gen != gen || wsmfs_now_ns() >= io->link_expire) {
		buf = (char *)wsmfs_zalloc(MAXPATHLEN);
		if (buf == NULL) {
			err = ENOMEM;
		} else {
			err = fuse_call_var(n->wm, ap->a_context, FUSE_READLINK, n->nodeid, NULL, 0, buf, MAXPATHLEN - 1, &len);
		}
		if (err == 0 && (len == 0 || memchr(buf, '\0', len) != NULL)) {
			WSMFS_LOG("READLINK node %llu: bad target (%lu bytes)", (unsigned long long)n->nodeid, (unsigned long)len);
			err = EIO;
		}
		if (err == 0) {
			char *l = (char *)wsmfs_zalloc(len);
			if (l == NULL) {
				err = ENOMEM;
			} else {
				memcpy(l, buf, len);
				if (io->link) {
					wsmfs_free(io->link, io->link_len);
				}
				io->link = l;
				io->link_len = (uint32_t)len;
				io->link_gen = gen;
				io->link_expire = wsmfs_now_ns() + ttl_ns(n->wm, 1, 0);   /* attribute TTL (60 s with the ring) */
			}
		}
		wsmfs_free(buf, MAXPATHLEN);
	}
	if (err == 0) {
		user_ssize_t k = uio_resid(ap->a_uio);
		if (k > (user_ssize_t)io->link_len) {
			k = io->link_len;
		}
		err = uiomove(io->link, (int)k, ap->a_uio);
	}
	lck_mtx_unlock(io->mtx);
	return err;
}

static int
wsmfs_vnop_symlink(struct vnop_symlink_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = NULLVP;
	struct wsmfs_node *dn = VTON(dvp);
	struct fuse_entry_out e;
	char nbuf[FUSE_NAME_MAX + 1];
	char *args;
	size_t tlen, alen;
	uint32_t len;
	int err;

	*ap->a_vpp = NULLVP;
	if (dn == NULL) {
		return EIO;
	}
	if (vfs_isrdonly(dn->wm->mp)) {
		return EROFS;
	}
	err = name_arg(ap->a_cnp, nbuf, sizeof(nbuf), &len);
	if (err) {
		return err;
	}
	tlen = strnlen(ap->a_target, MAXPATHLEN);
	if (tlen == 0) {
		return ENOENT;
	}
	if (tlen >= MAXPATHLEN) {
		return ENAMETOOLONG;
	}
	alen = len + 1 + tlen + 1;   /* name\0target\0 */
	args = (char *)wsmfs_zalloc(alen);
	if (args == NULL) {
		return ENOMEM;
	}
	memcpy(args, nbuf, len + 1);
	memcpy(args + len + 1, ap->a_target, tlen);
	err = fuse_simple(dn->wm, ap->a_context, FUSE_SYMLINK, dn->nodeid, args, alen, NULL, 0, &e, sizeof(e), sizeof(e),
	    NULL);
	wsmfs_free(args, alen);
	if (err) {
		return err;
	}
	cache_purge_negatives(dvp);
	dir_modified(dn);
	err = entry_to_vnode(dn, dvp, ap->a_cnp, nbuf, len, &e, FUSE_S_IFLNK, &vp);
	if (err == 0) {
		*ap->a_vpp = vp;
	}
	return err;
}

static int
wsmfs_vnop_remove(struct vnop_remove_args *ap)
{
	struct wsmfs_node *dn = VTON(ap->a_dvp);
	char nbuf[FUSE_NAME_MAX + 1];
	uint32_t len;
	int err;

	if (dn == NULL) {
		return EIO;
	}
	if (vfs_isrdonly(dn->wm->mp)) {
		return EROFS;
	}
	if (vnode_vtype(ap->a_vp) == VDIR) {
		return EPERM;
	}
	err = name_arg(ap->a_cnp, nbuf, sizeof(nbuf), &len);
	if (err == 0) {
		err = fuse_simple(dn->wm, ap->a_context, FUSE_UNLINK, dn->nodeid, nbuf, len + 1, NULL, 0, NULL, 0, 0, NULL);
	}
	if (err == 0) {
		name_gone(dn, ap->a_vp);
	}
	return err;
}

static int
wsmfs_vnop_rmdir(struct vnop_rmdir_args *ap)
{
	struct wsmfs_node *dn = VTON(ap->a_dvp);
	char nbuf[FUSE_NAME_MAX + 1];
	uint32_t len;
	int err;

	if (dn == NULL) {
		return EIO;
	}
	if (vfs_isrdonly(dn->wm->mp)) {
		return EROFS;
	}
	if (vnode_vtype(ap->a_vp) != VDIR) {
		return ENOTDIR;
	}
	err = name_arg(ap->a_cnp, nbuf, sizeof(nbuf), &len);
	if (err == 0) {
		err = fuse_simple(dn->wm, ap->a_context, FUSE_RMDIR, dn->nodeid, nbuf, len + 1, NULL, 0, NULL, 0, 0, NULL);
	}
	if (err == 0) {
		name_gone(dn, ap->a_vp);
	}
	return err;
}

static int
wsmfs_vnop_rename(struct vnop_rename_args *ap)
{
	struct wsmfs_node *fdn = VTON(ap->a_fdvp), *tdn = VTON(ap->a_tdvp), *fn = VTON(ap->a_fvp), *old = NULL;
	struct wsmfs_mount *wm;
	struct fuse_rename_in ri;
	char names[2 * (FUSE_NAME_MAX + 1)];
	uint32_t l1 = 0, l2 = 0;
	int err;

	if (fdn == NULL || tdn == NULL || fn == NULL) {
		return EIO;
	}
	wm = fdn->wm;
	if (vfs_isrdonly(wm->mp)) {
		return EROFS;
	}
	err = name_arg(ap->a_fcnp, names, FUSE_NAME_MAX + 1, &l1);
	if (err == 0) {
		err = name_arg(ap->a_tcnp, names + l1 + 1, FUSE_NAME_MAX + 1, &l2);
	}
	if (err) {
		return err;
	}
	bzero(&ri, sizeof(ri));
	ri.newdir = tdn->nodeid;
	err = fuse_simple(wm, ap->a_context, FUSE_RENAME, fdn->nodeid, &ri, sizeof(ri), names, l1 + l2 + 2, NULL, 0, 0,
	    NULL);
	if (err) {
		return err;
	}
	cache_purge(ap->a_fvp);
	if (ap->a_tvp != NULLVP) {
		cache_purge(ap->a_tvp);
	}
	cache_purge_negatives(ap->a_tdvp);

	lck_mtx_lock(wm->mtx);
	if (ap->a_tvp != NULLVP && VTON(ap->a_tvp) != NULL) {
		struct wsmfs_node *tn = VTON(ap->a_tvp);
		dentry_unhash_locked(tn);
		tn->attr_expire = 0;
	}
	/* move fn's dentry to (tdn, new name); the host keeps the nodeid of a renamed path */
	dentry_unhash_locked(fn);
	{
		char *nm = (char *)wsmfs_zalloc(l2 + 1);
		if (nm != NULL) {
			uint32_t h = name_hash(names + l1 + 1, l2);
			memcpy(nm, names + l1 + 1, l2);
			fn->name = nm;
			fn->namelen = l2;
			fn->name_hash = h;
			LIST_INSERT_HEAD(&wm->namehash[name_bucket(tdn->nodeid, h)], fn, name_link);
		}
	}
	fn->parent_id = tdn->nodeid;
	fn->dentry_dir_gen = tdn->dir_gen;
	fn->entry_expire = wsmfs_now_ns() + ttl_ns(wm, 1, 0);
	fn->attr_expire = 0;
	if (fn->pparent != tdn) {
		old = fn->pparent;
		node_ref_locked(tdn);
		fn->pparent = tdn;
		if (old != NULL) {
			node_rele_locked(old);
		}
	}
	lck_mtx_unlock(wm->mtx);
	dir_modified(fdn);
	if (tdn != fdn) {
		dir_modified(tdn);
	}
	return 0;
}

static int
wsmfs_vnop_setattr(struct vnop_setattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_mount *wm;
	struct wsmfs_nio *io;
	struct fuse_setattr_in si;
	struct fuse_attr_out ao;
	int err = 0;

	if (n == NULL || n->io == NULL) {
		return EIO;
	}
	wm = n->wm;
	io = n->io;
	if (vfs_isrdonly(wm->mp)) {
		return EROFS;
	}
	bzero(&si, sizeof(si));
	if (VATTR_IS_ACTIVE(vap, va_data_size)) {
		if (vnode_vtype(vp) == VDIR) {
			return EISDIR;
		}
		si.valid |= FATTR_SIZE;
		si.size = (uint64_t)vap->va_data_size;
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		si.valid |= FATTR_ATIME | ((vap->va_vaflags & VA_UTIMES_NULL) ? FATTR_ATIME_NOW : 0);
		si.atime = (uint64_t)vap->va_access_time.tv_sec;
		si.atimensec = (uint32_t)vap->va_access_time.tv_nsec;
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		si.valid |= FATTR_MTIME | ((vap->va_vaflags & VA_UTIMES_NULL) ? FATTR_MTIME_NOW : 0);
		si.mtime = (uint64_t)vap->va_modify_time.tv_sec;
		si.mtimensec = (uint32_t)vap->va_modify_time.tv_nsec;
	}
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		/* forwarded so the host can persist it (e.g. the x bit); a host that ignores it returns the old mode */
		si.valid |= FATTR_MODE;
		si.mode = (uint32_t)(vap->va_mode & 07777);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags) && vap->va_flags != 0) {
		return ENOTSUP;   /* no BSD file flags on the host */
	}

	lck_mtx_lock(io->mtx);
	if (si.valid) {
		if ((si.valid & FATTR_SIZE) && io->fh_wr != 0) {
			si.valid |= FATTR_FH;
			si.fh = io->fh_wr;
		}
		err = fuse_simple(wm, ap->a_context, FUSE_SETATTR, n->nodeid, &si, sizeof(si), NULL, 0, &ao, sizeof(ao),
		    sizeof(ao), NULL);
		if (err == 0) {
			lck_mtx_lock(wm->mtx);
			n->attr_expire = 0;   /* our own change: not a host-side change */
			n->local_mod_ns = wsmfs_now_ns();
			(void)node_set_attr_locked(n, &ao.attr, ttl_ns(wm, ao.attr_valid, ao.attr_valid_nsec));
			n->data_gen++;
			lck_mtx_unlock(wm->mtx);
			chunk_drop(&io->cur, 0);
			chunk_drop(&io->ra, 1);
		}
	}
	lck_mtx_unlock(io->mtx);
	if (err) {
		return err;
	}
	if ((si.valid & FATTR_SIZE) && vnode_vtype(vp) == VREG) {
		(void)ubc_setsize(vp, (off_t)ao.attr.size);
	}
	/* The host has no Unix owners/modes: accept chmod/chown/times we cannot store as no-ops so tools keep working. */
	VATTR_SET_SUPPORTED(vap, va_data_size);
	VATTR_SET_SUPPORTED(vap, va_access_time);
	VATTR_SET_SUPPORTED(vap, va_modify_time);
	VATTR_SET_SUPPORTED(vap, va_mode);
	VATTR_SET_SUPPORTED(vap, va_uid);
	VATTR_SET_SUPPORTED(vap, va_gid);
	VATTR_SET_SUPPORTED(vap, va_flags);
	VATTR_SET_SUPPORTED(vap, va_create_time);
	VATTR_SET_SUPPORTED(vap, va_change_time);
	VATTR_SET_SUPPORTED(vap, va_backup_time);
	return 0;
}

/* Write-through: every write(2) becomes FUSE WRITEs of up to max_write bytes, copied straight from the caller into
 * the slot's request area. */
static int
wsmfs_vnop_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_mount *wm;
	struct wsmfs_nio *io;
	off_t end = 0;
	int err = 0, grew = 0;

	if (n == NULL || n->io == NULL) {
		return EIO;
	}
	wm = n->wm;
	io = n->io;
	if (vfs_isrdonly(wm->mp)) {
		return EROFS;
	}
	if (vnode_vtype(vp) == VDIR) {
		return EISDIR;
	}
	if (vnode_vtype(vp) != VREG) {
		return EPERM;
	}
	if (uio_resid(uio) <= 0) {
		return 0;
	}

	lck_mtx_lock(io->mtx);
	err = ensure_fh(n, io, FH_WR, ap->a_context);
	if (err == 0 && (ap->a_ioflag & IO_APPEND)) {
		struct fuse_attr a;
		err = node_getattr(n, vp, ap->a_context, 1, &a);
		if (err == 0) {
			uio_setoffset(uio, (off_t)a.size);
		}
	}
	if (err == 0 && uio_offset(uio) < 0) {
		err = EINVAL;
	}
	chunk_drop(&io->cur, 0);
	chunk_drop(&io->ra, 1);

	while (err == 0 && uio_resid(uio) > 0) {
		off_t off = uio_offset(uio);
		user_ssize_t before = uio_resid(uio);
		uint32_t chunk = before > (user_ssize_t)wm->max_write ? wm->max_write : (uint32_t)before;
		struct fuse_in_header h;
		struct fuse_write_in wi;
		struct fuse_write_out wo;
		struct wsmfs_slot *s;
		const uint8_t *rsp = NULL, *pl = NULL;
		size_t rl = 0, plen = 0, cap;
		uint8_t *rq;

		if (mount_stale(wm)) {
			err = EIO;
			break;
		}
		err = wsmfs_slot_get(wm->ch, 0, &s);
		if (err) {
			break;
		}
		bzero(&wi, sizeof(wi));
		wi.fh = io->fh_wr;
		wi.offset = (uint64_t)off;
		wi.size = chunk;
		fuse_fill_hdr(wm, &h, FUSE_WRITE, n->nodeid, sizeof(wi) + chunk, ap->a_context);
		rq = (uint8_t *)wsmfs_slot_req(s, &cap);
		memcpy(rq, &h, sizeof(h));
		memcpy(rq + sizeof(h), &wi, sizeof(wi));
		err = uiomove((char *)(rq + sizeof(h) + sizeof(wi)), (int)chunk, uio);
		if (err == 0) {
			err = wsmfs_slot_submit(s, sizeof(h) + sizeof(wi) + chunk,
			    sizeof(struct fuse_out_header) + sizeof(wo), h.unique);
		}
		if (err == 0) {
			err = wsmfs_slot_wait(s, &rsp, &rl);
		}
		if (err == 0) {
			err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
		}
		if (err == 0) {
			if (plen < sizeof(wo)) {
				err = EIO;
			} else {
				memcpy(&wo, pl, sizeof(wo));
				if (wo.size != chunk) {
					WSMFS_LOG("WRITE node %llu: host wrote %u of %u bytes", (unsigned long long)n->nodeid,
					    wo.size, chunk);
					err = EIO;
				}
			}
		}
		wsmfs_slot_put(s);
		if (err) {
			/* report only what reached the host: put the uio back to before this chunk */
			uio_setoffset(uio, off);
			uio_setresid(uio, before);
			break;
		}
		end = off + (off_t)chunk;
	}

	if (end > 0) {
		lck_mtx_lock(wm->mtx);
		if ((uint64_t)end > n->attr.size) {
			n->attr.size = (uint64_t)end;
			n->attr.blocks = (n->attr.size + 511) / 512;
			grew = 1;
		}
		n->attr_expire = 0;   /* refetch mtime on the next stat (our own change, not a host-side one) */
		n->local_mod_ns = wsmfs_now_ns();
		n->data_gen++;
		lck_mtx_unlock(wm->mtx);
	}
	lck_mtx_unlock(io->mtx);
	if (grew) {
		(void)ubc_setsize(vp, end);
	}
	if (end > 0 && ubc_pages_resident(vp)) {
		/* mmap'ed pages of this file are now stale: drop them (outside io->mtx: this may page out) */
		(void)ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC | UBC_INVALIDATE);
	}
	return err;
}

static int
wsmfs_vnop_fsync(struct vnop_fsync_args *ap)
{
	struct wsmfs_node *n = VTON(ap->a_vp);
	struct wsmfs_nio *io;
	struct fuse_fsync_in fi;
	int err = 0;

	if (n == NULL || n->io == NULL || vfs_isrdonly(n->wm->mp)) {
		return 0;
	}
	io = n->io;
	lck_mtx_lock(io->mtx);
	if (io->fh_wr != 0) {
		bzero(&fi, sizeof(fi));
		fi.fh = io->fh_wr;
		err = fuse_simple(n->wm, ap->a_context, FUSE_FSYNC, n->nodeid, &fi, sizeof(fi), NULL, 0, NULL, 0, 0, NULL);
		if (err == ENOSYS) {
			err = 0;
		}
	}
	lck_mtx_unlock(io->mtx);
	return err;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* M5-lite: mmap / pagein / pageout straight between the UPL and FUSE READ/WRITE (no cluster layer yet)               */

/* FUSE READ of up to max_read bytes into dst; *got = bytes the host returned. */
static int
fuse_read_into(struct wsmfs_mount *wm, uint64_t nodeid, uint64_t fh, off_t off, uint32_t size, uint8_t *dst,
    uint32_t *got, vfs_context_t ctx)
{
	struct fuse_in_header h;
	struct fuse_read_in ri;
	struct wsmfs_slot *s;
	const uint8_t *rsp = NULL, *pl = NULL;
	size_t rl = 0, plen = 0, cap;
	uint8_t *rq;
	int err;

	*got = 0;
	if (mount_stale(wm)) {
		return EIO;
	}
	err = wsmfs_slot_get(wm->ch, 0, &s);
	if (err) {
		return err;
	}
	bzero(&ri, sizeof(ri));
	ri.fh = fh;
	ri.offset = (uint64_t)off;
	ri.size = size;
	fuse_fill_hdr(wm, &h, FUSE_READ, nodeid, sizeof(ri), ctx);
	rq = (uint8_t *)wsmfs_slot_req(s, &cap);
	memcpy(rq, &h, sizeof(h));
	memcpy(rq + sizeof(h), &ri, sizeof(ri));
	err = wsmfs_slot_submit(s, sizeof(h) + sizeof(ri), sizeof(struct fuse_out_header) + size, h.unique);
	if (err == 0) {
		err = wsmfs_slot_wait(s, &rsp, &rl);
	}
	if (err == 0) {
		err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
	}
	if (err == 0 && plen > size) {
		err = EIO;
	}
	if (err == 0) {
		memcpy(dst, pl, plen);
		*got = (uint32_t)plen;
	}
	wsmfs_slot_put(s);
	wsmfs_vst.fuse_read++;
	return err;
}

static int
fuse_write_from(struct wsmfs_mount *wm, uint64_t nodeid, uint64_t fh, off_t off, uint32_t size, const uint8_t *src,
    vfs_context_t ctx)
{
	struct fuse_in_header h;
	struct fuse_write_in wi;
	struct fuse_write_out wo;
	struct wsmfs_slot *s;
	const uint8_t *rsp = NULL, *pl = NULL;
	size_t rl = 0, plen = 0, cap;
	uint8_t *rq;
	int err;

	if (mount_stale(wm)) {
		return EIO;
	}
	err = wsmfs_slot_get(wm->ch, 0, &s);
	if (err) {
		return err;
	}
	bzero(&wi, sizeof(wi));
	wi.fh = fh;
	wi.offset = (uint64_t)off;
	wi.size = size;
	fuse_fill_hdr(wm, &h, FUSE_WRITE, nodeid, sizeof(wi) + size, ctx);
	rq = (uint8_t *)wsmfs_slot_req(s, &cap);
	memcpy(rq, &h, sizeof(h));
	memcpy(rq + sizeof(h), &wi, sizeof(wi));
	memcpy(rq + sizeof(h) + sizeof(wi), src, size);
	err = wsmfs_slot_submit(s, sizeof(h) + sizeof(wi) + size, sizeof(struct fuse_out_header) + sizeof(wo), h.unique);
	if (err == 0) {
		err = wsmfs_slot_wait(s, &rsp, &rl);
	}
	if (err == 0) {
		err = fuse_check_reply(rsp, rl, h.unique, &pl, &plen);
	}
	if (err == 0) {
		if (plen < sizeof(wo)) {
			err = EIO;
		} else {
			memcpy(&wo, pl, sizeof(wo));
			if (wo.size != size) {
				err = EIO;
			}
		}
	}
	wsmfs_slot_put(s);
	return err;
}

/* pager handle, io->pg_mtx held */
static int
ensure_fh_pg(struct wsmfs_node *n, struct wsmfs_nio *io, vfs_context_t ctx)
{
	struct fuse_open_in oi;
	struct fuse_open_out oo;
	int err;

	if (io->fh_pg != 0) {
		return 0;
	}
	bzero(&oi, sizeof(oi));
	oi.flags = vfs_isrdonly(n->wm->mp) ? FUSE_O_RDONLY : FUSE_O_RDWR;
	err = fuse_simple(n->wm, ctx, FUSE_OPEN, n->nodeid, &oi, sizeof(oi), NULL, 0, &oo, sizeof(oo), sizeof(oo), NULL);
	if (err == 0 && oo.fh == 0) {
		err = EIO;
	}
	if (err == 0) {
		io->fh_pg = oo.fh;
	}
	return err;
}

static int
wsmfs_vnop_mmap(struct vnop_mmap_args *ap)
{
	return vnode_vtype(ap->a_vp) == VREG ? 0 : ENODEV;
}

static int
wsmfs_vnop_mnomap(struct vnop_mnomap_args *ap)
{
	(void)ap;
	return 0;
}

static int
wsmfs_vnop_pagein(struct vnop_pagein_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	upl_t pl = ap->a_pl;
	off_t foff = ap->a_f_offset, fsize;
	size_t size = ap->a_size, done = 0;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	vm_offset_t va = 0;
	int err = 0;

	if (pl == NULL) {
		return EINVAL;   /* no VFS_TBLVNOP_PAGEINV2: the VM always passes a UPL */
	}
	if (n == NULL || n->io == NULL || vnode_vtype(vp) != VREG || foff < 0 || size == 0) {
		err = EINVAL;
		goto out_abort;
	}
	if (ubc_upl_map(pl, &va) != KERN_SUCCESS) {
		err = EIO;
		goto out_abort;
	}
	fsize = ubc_getsize(vp);
	lck_mtx_lock(n->io->pg_mtx);
	err = ensure_fh_pg(n, n->io, ap->a_context);
	while (err == 0 && done < size) {
		uint32_t want = (uint32_t)((size - done) > n->wm->max_read ? n->wm->max_read : (size - done)), got = 0;
		off_t at = foff + (off_t)done;
		if (at >= fsize) {
			break;
		}
		err = fuse_read_into(n->wm, n->nodeid, n->io->fh_pg, at, want, (uint8_t *)va + ap->a_pl_offset + done, &got,
		    ap->a_context);
		if (err) {
			break;
		}
		done += got;
		if (got < want) {
			break;   /* EOF on the host */
		}
	}
	lck_mtx_unlock(n->io->pg_mtx);
	if (err == 0 && done < size) {
		bzero((uint8_t *)va + ap->a_pl_offset + done, size - done);   /* past EOF: zero-fill */
	}
	(void)ubc_upl_unmap(pl);
	if (err) {
		goto out_abort;
	}
	if (!nocommit) {
		(void)ubc_upl_commit_range(pl, ap->a_pl_offset, (upl_size_t)size,
		    UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return 0;

out_abort:
	if (!nocommit) {
		(void)ubc_upl_abort_range(pl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
	}
	return err;
}

static int
wsmfs_vnop_pageout(struct vnop_pageout_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	upl_t pl = ap->a_pl;
	off_t foff = ap->a_f_offset, fsize;
	size_t size = ap->a_size, len, done = 0;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	vm_offset_t va = 0;
	int err = 0;

	if (pl == NULL) {
		return EINVAL;
	}
	if (n == NULL || n->io == NULL || vnode_vtype(vp) != VREG || foff < 0 || size == 0) {
		err = EINVAL;
		goto out_abort;
	}
	if (vfs_isrdonly(n->wm->mp)) {
		err = EROFS;
		goto out_abort;
	}
	fsize = ubc_getsize(vp);
	if (foff >= fsize) {
		/* entirely past EOF (file was truncated): nothing to write */
		if (!nocommit) {
			(void)ubc_upl_commit_range(pl, ap->a_pl_offset, (upl_size_t)size,
			    UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
		}
		return 0;
	}
	len = (size_t)((fsize - foff) < (off_t)size ? (fsize - foff) : (off_t)size);   /* never extend the file */
	if (ubc_upl_map(pl, &va) != KERN_SUCCESS) {
		err = EIO;
		goto out_abort;
	}
	lck_mtx_lock(n->io->pg_mtx);
	err = ensure_fh_pg(n, n->io, ap->a_context);
	while (err == 0 && done < len) {
		uint32_t chunk = (uint32_t)((len - done) > n->wm->max_write ? n->wm->max_write : (len - done));
		err = fuse_write_from(n->wm, n->nodeid, n->io->fh_pg, foff + (off_t)done, chunk,
		    (const uint8_t *)va + ap->a_pl_offset + done, ap->a_context);
		done += chunk;
	}
	lck_mtx_unlock(n->io->pg_mtx);
	(void)ubc_upl_unmap(pl);
	if (err) {
		goto out_abort;
	}
	lck_mtx_lock(n->wm->mtx);
	n->attr_expire = 0;
	n->local_mod_ns = wsmfs_now_ns();
	n->data_gen++;
	lck_mtx_unlock(n->wm->mtx);
	if (!nocommit) {
		(void)ubc_upl_commit_range(pl, ap->a_pl_offset, (upl_size_t)size,
		    UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return 0;

out_abort:
	if (!nocommit) {
		(void)ubc_upl_abort_range(pl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_FREE_ON_EMPTY);
	}
	return err;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* inactive / reclaim                                                                                                 */

static int
wsmfs_vnop_inactive(struct vnop_inactive_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp);
	struct wsmfs_nio *io;

	if (n == NULL || n->io == NULL) {
		return 0;
	}
	io = n->io;
	/* no more users: give back lazily opened handles and held slots; keep the vnode itself cached */
	lck_mtx_lock(io->mtx);
	chunk_drop(&io->cur, 0);
	chunk_drop(&io->ra, 1);
	if (io->open_rd == 0) {
		release_fh(n, io, FH_RD, 0);
	}
	if (io->open_wr == 0) {
		release_fh(n, io, FH_WR, 0);
	}
	if (io->open_dir == 0) {
		release_fh(n, io, FH_DIR, 0);
	}
	lck_mtx_unlock(io->mtx);
	/* inactive: no users and no mappings left (a mapping holds a usecount), so the pager handle can go too; keeping it
	 * would pin a host handle of a path that may soon be renamed over (git lock files) */
	lck_mtx_lock(io->pg_mtx);
	if (io->fh_pg != 0) {
		(void)fuse_release(n->wm, n->nodeid, io->fh_pg, 0, 0);
		io->fh_pg = 0;
	}
	lck_mtx_unlock(io->pg_mtx);
	return 0;
}

static int
wsmfs_vnop_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct wsmfs_node *n = VTON(vp), *pp = NULL;
	struct wsmfs_mount *wm;
	struct wsmfs_nio *io = NULL;

	if (n == NULL) {
		vnode_clearfsnode(vp);
		return 0;
	}
	wm = n->wm;
	lck_mtx_lock(wm->mtx);
	if (n->vp == vp) {
		io = n->io;
		n->io = NULL;
		n->vp = NULLVP;
		n->vid = 0;
		pp = n->pparent;
		n->pparent = NULL;
		if (n->ref == 0 && !n->vbusy && n != wm->root && !n->in_lru) {
			TAILQ_INSERT_TAIL(&wm->lru, n, lru_link);
			n->in_lru = 1;
			wm->lru_count++;
		}
	}
	wakeup(&n->vbusy);
	wsmfs_vst.reclaims++;
	lck_mtx_unlock(wm->mtx);

	if (io != NULL) {
		/* reclaim cannot fail; handles still open (forced unmount) are released without waiting for a reply */
		chunk_drop(&io->cur, 0);
		chunk_drop(&io->ra, 1);
		release_fh(n, io, FH_RD, 1);
		release_fh(n, io, FH_WR, 1);
		release_fh(n, io, FH_DIR, 1);
		if (io->fh_pg != 0) {
			(void)fuse_release(wm, n->nodeid, io->fh_pg, 0, 1);
			io->fh_pg = 0;
		}
		dirbuf_free(io->db);
		io->db = NULL;
		nio_free(io);
	}
	if (pp != NULL) {
		node_rele(pp);
	}
	vnode_clearfsnode(vp);
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* registration                                                                                                       */

#define WSMFS_VOP(f) ((int (*)(void *))(f))

static const struct vnodeopv_entry_desc wsmfs_vnodeop_entries[] = {
	{ &vnop_default_desc,     WSMFS_VOP(vn_default_error) },
	{ &vnop_lookup_desc,      WSMFS_VOP(wsmfs_vnop_lookup) },
	{ &vnop_open_desc,        WSMFS_VOP(wsmfs_vnop_open) },
	{ &vnop_close_desc,       WSMFS_VOP(wsmfs_vnop_close) },
	{ &vnop_access_desc,      WSMFS_VOP(wsmfs_vnop_access) },
	{ &vnop_getattr_desc,     WSMFS_VOP(wsmfs_vnop_getattr) },
	{ &vnop_setattr_desc,     WSMFS_VOP(wsmfs_vnop_setattr) },
	{ &vnop_read_desc,        WSMFS_VOP(wsmfs_vnop_read) },
	{ &vnop_write_desc,       WSMFS_VOP(wsmfs_vnop_write) },
	{ &vnop_readdir_desc,     WSMFS_VOP(wsmfs_vnop_readdir) },
	{ &vnop_create_desc,      WSMFS_VOP(wsmfs_vnop_create) },
	{ &vnop_mkdir_desc,       WSMFS_VOP(wsmfs_vnop_mkdir) },
	{ &vnop_symlink_desc,     WSMFS_VOP(wsmfs_vnop_symlink) },
	{ &vnop_readlink_desc,    WSMFS_VOP(wsmfs_vnop_readlink) },
	{ &vnop_remove_desc,      WSMFS_VOP(wsmfs_vnop_remove) },
	{ &vnop_rmdir_desc,       WSMFS_VOP(wsmfs_vnop_rmdir) },
	{ &vnop_rename_desc,      WSMFS_VOP(wsmfs_vnop_rename) },
	{ &vnop_pathconf_desc,    WSMFS_VOP(wsmfs_vnop_pathconf) },
	{ &vnop_getxattr_desc,    WSMFS_VOP(wsmfs_vnop_getxattr) },
	{ &vnop_listxattr_desc,   WSMFS_VOP(wsmfs_vnop_listxattr) },
	{ &vnop_setxattr_desc,    WSMFS_VOP(wsmfs_vnop_setxattr) },
	{ &vnop_removexattr_desc, WSMFS_VOP(wsmfs_vnop_removexattr) },
	{ &vnop_fsync_desc,       WSMFS_VOP(wsmfs_vnop_fsync) },
	{ &vnop_mmap_desc,        WSMFS_VOP(wsmfs_vnop_mmap) },
	{ &vnop_mnomap_desc,      WSMFS_VOP(wsmfs_vnop_mnomap) },
	{ &vnop_pagein_desc,      WSMFS_VOP(wsmfs_vnop_pagein) },
	{ &vnop_pageout_desc,     WSMFS_VOP(wsmfs_vnop_pageout) },
	{ &vnop_inactive_desc,    WSMFS_VOP(wsmfs_vnop_inactive) },
	{ &vnop_reclaim_desc,     WSMFS_VOP(wsmfs_vnop_reclaim) },
	{ NULL, NULL }
};

static struct vnodeopv_desc wsmfs_vnodeopv_desc = { &wsmfs_vnodeop_p, wsmfs_vnodeop_entries };
static struct vnodeopv_desc *wsmfs_vnodeopv_descs[] = { &wsmfs_vnodeopv_desc, NULL };

static struct vfsops wsmfs_vfsops = {
	.vfs_mount   = wsmfs_vfs_mount,
	.vfs_start   = wsmfs_vfs_start,
	.vfs_unmount = wsmfs_vfs_unmount,
	.vfs_root    = wsmfs_vfs_root,
	.vfs_getattr = wsmfs_vfs_getattr,
	.vfs_sync    = wsmfs_vfs_sync,
};

SYSCTL_DECL(_vfs_wsmfs);
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, attr_ttl_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_attr_ttl_ms, 0,
    "-1 = host TTLs; >= 0 overrides (mounts without -o ttl)");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, readdir_bytes, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_readdir_bytes, 0, "");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, max_held, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_max_held, 0, "");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, max_lru, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_max_lru, 0, "");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, readahead, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_ra_enable, 0, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_fuse_lookup, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.fuse_lookup, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_dentry_hit, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.dentry_hit, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_neg_enter, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.neg_enter, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_fuse_getattr, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.fuse_getattr, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_attr_hit, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.attr_hit, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_readdirplus, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.readdirplus, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_rd_entries, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.rd_entries, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_fuse_read, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.fuse_read, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_ra_issued, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.ra_issued, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_ra_hit, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.ra_hit, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_ra_wasted, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.ra_wasted, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_cache_hit, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.cache_hit, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_forgets, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.forgets, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_vnodes, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.vnodes, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_reclaims, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.reclaims, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_n_inode, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.n_inode, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_n_entry, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.n_entry, "");
SYSCTL_QUAD(_vfs_wsmfs, OID_AUTO, v_n_all, CTLFLAG_RD | CTLFLAG_LOCKED, &wsmfs_vst.n_all, "");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, noxattr_set_errno, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_noxattr_set_errno, 0,
    "setxattr result without -o xattr: 0 = discard, else errno (EPERM = 1)");
SYSCTL_INT(_vfs_wsmfs, OID_AUTO, ring_ttl_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &wsmfs_ring_ttl_ms, 0,
    "default TTL when the device has an invalidation ring");

static struct sysctl_oid *const g_vfs_oids[] = {
	&sysctl__vfs_wsmfs_attr_ttl_ms, &sysctl__vfs_wsmfs_readdir_bytes, &sysctl__vfs_wsmfs_max_held,
	&sysctl__vfs_wsmfs_max_lru, &sysctl__vfs_wsmfs_readahead, &sysctl__vfs_wsmfs_v_fuse_lookup,
	&sysctl__vfs_wsmfs_v_dentry_hit, &sysctl__vfs_wsmfs_v_neg_enter, &sysctl__vfs_wsmfs_v_fuse_getattr,
	&sysctl__vfs_wsmfs_v_attr_hit, &sysctl__vfs_wsmfs_v_readdirplus, &sysctl__vfs_wsmfs_v_rd_entries,
	&sysctl__vfs_wsmfs_v_fuse_read, &sysctl__vfs_wsmfs_v_ra_issued, &sysctl__vfs_wsmfs_v_ra_hit,
	&sysctl__vfs_wsmfs_v_ra_wasted, &sysctl__vfs_wsmfs_v_cache_hit, &sysctl__vfs_wsmfs_v_forgets,
	&sysctl__vfs_wsmfs_v_vnodes, &sysctl__vfs_wsmfs_v_reclaims,
	&sysctl__vfs_wsmfs_v_n_inode, &sysctl__vfs_wsmfs_v_n_entry, &sysctl__vfs_wsmfs_v_n_all, &sysctl__vfs_wsmfs_ring_ttl_ms,
	&sysctl__vfs_wsmfs_noxattr_set_errno,
};

/*
 * vfs_fsadd() panics ("vfs_fsadd: bad operation") when a vnode operation descriptor in our table has vdesc_offset == 0, i.e. the kernel has not
 * numbered the descriptors yet (vfs_op_init() has not run). IOKit can load this kext from PCI matching about 2 s after a COLD boot, racing
 * the VFS layer's initialisation (7 of 7 cold starts panicked on the real Mac; warm reboots did not). So: wait until every descriptor is numbered,
 * and never register (fail with EAGAIN, no panic) if that does not happen within 60 s; the boot-time mount daemon retries the load.
 */
static int g_vfs_ready_chan;

static int
wsmfs_vfs_ops_ready(void)
{
	const struct vnodeopv_entry_desc *e;

	for (e = wsmfs_vnodeop_entries; e->opve_op != NULL; e++) {
		/* struct vnodeop_desc is opaque in the public headers; its first member is `int vdesc_offset` (bsd/sys/vnode_if.h, unchanged for decades) */
		if (e->opve_op != &vnop_default_desc && *(const volatile int *)e->opve_op == 0) {
			return 0;
		}
	}
	return 1;
}

int
wsmfs_vfs_register(void)
{
	struct vfs_fsentry vfe;
	size_t i;
	int err, tries;

	for (tries = 0; !wsmfs_vfs_ops_ready(); tries++) {
		struct timespec ts = { 0, 100 * 1000 * 1000 };

		if (tries >= 600) {
			WSMFS_LOG("VFS operation table not initialised after 60 s: not registering");
			return EAGAIN;
		}
		(void)msleep(&g_vfs_ready_chan, NULL, PWAIT, "wsmfs_vfsrdy", &ts);
	}
	if (tries > 0) {
		WSMFS_LOG("waited %d ms for the kernel to number the VFS operations", tries * 100);
	}
	bzero(&vfe, sizeof(vfe));
	vfe.vfe_vfsops = &wsmfs_vfsops;
	vfe.vfe_vopcnt = 1;
	vfe.vfe_opvdescs = wsmfs_vnodeopv_descs;
	vfe.vfe_fstypenum = 0;
	(void)strlcpy(vfe.vfe_fsname, WSMFS_FSNAME, sizeof(vfe.vfe_fsname));
	/* NOT VFS_TBLLOCALVOL: with it mount() failed with EFAULT on macOS 26 (experiment 1). MNT_LOCAL is set per mount. */
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM | VFS_TBL64BITREADY;
	err = vfs_fsadd(&vfe, &g_vfstable);
	if (err) {
		g_vfstable = NULL;
		WSMFS_LOG("vfs_fsadd(\"%s\") failed: %d (is WsmFs.kext loaded? it registers the same name)", WSMFS_FSNAME, err);
		return err;
	}
	for (i = 0; i < sizeof(g_vfs_oids) / sizeof(g_vfs_oids[0]); i++) {
		sysctl_register_oid(g_vfs_oids[i]);
	}
	return 0;
}

int
wsmfs_vfs_unregister(void)
{
	size_t i;
	int err;

	if (g_vfstable == NULL) {
		return 0;
	}
	err = vfs_fsremove(g_vfstable);
	if (err) {
		return err;   /* EBUSY while mounted */
	}
	g_vfstable = NULL;
	for (i = sizeof(g_vfs_oids) / sizeof(g_vfs_oids[0]); i-- > 0;) {
		sysctl_unregister_oid(g_vfs_oids[i]);
	}
	return 0;
}
