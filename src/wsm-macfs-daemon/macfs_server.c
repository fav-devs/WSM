/*
 * macfs_server.c - FUSE server over POSIX (see macfs_server.h). Defensive by design: every length in a request is checked
 * against the request size, every name is validated (no '/', no NUL, not "." / ".."), nothing follows a symlink in the
 * last component (O_NOFOLLOW / lstat), and the reply never exceeds the caller's capacity.
 */
#if defined(__linux__)
#define _GNU_SOURCE 1
#endif
#include "macfs_server.h"
#include "wsmfs_fuse.h"
#include "wsm_fs_proto.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
/* enum vtype from <sys/vnode.h> (kernel-only header): the values getattrlist returns in ATTR_CMN_OBJTYPE */
#ifndef VREG
enum { VREG = 1, VDIR = 2, VBLK = 3, VCHR = 4, VLNK = 5, VSOCK = 6, VFIFO = 7 };
#endif
#endif
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/xattr.h>
#else
#include <sys/vfs.h>
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

/* Linux open flags on the wire */
#define LX_O_ACCMODE   0x3u
#define LX_O_CREAT     0x40u
#define LX_O_EXCL      0x80u
#define LX_O_TRUNC     0x200u
#define LX_O_APPEND    0x400u
/* Linux errno values used directly */
#define LX_EPERM 1
#define LX_ENOENT 2
#define LX_EIO 5
#define LX_EBADF 9
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EEXIST 17
#define LX_ENOTDIR 20
#define LX_EISDIR 21
#define LX_EINVAL 22
#define LX_EROFS 30
#define LX_ERANGE 34
#define LX_ENAMETOOLONG 36
#define LX_ENOSYS 38
#define LX_ELOOP 40
#define LX_ENODATA 61
#define LX_ENOTSUP 95

#define GETATTR_FH 1u
#define RENAME_NOREPLACE_LX 1u
#define RENAME_EXCHANGE_LX 2u

struct fuse_init_in36 { uint32_t major, minor, max_readahead, flags, flags2, unused[11]; };
struct fuse_rename2_in { uint64_t newdir; uint32_t flags, padding; };
struct fuse_link_in { uint64_t oldnodeid; };

/* ---- stat abstraction --------------------------------------------------------------------------------------------- */
struct mstat {
    uint64_t ino, size, blocks, dev;
    struct timespec at, mt, ct, bt;
    uint32_t mode, nlink, uid, gid, flags, rdev, blksize;
    int has_bt;
};

static void mstat_from(struct mstat *m, const struct stat *st)
{
    memset(m, 0, sizeof(*m));
    m->ino = (uint64_t)st->st_ino;
    m->size = (uint64_t)st->st_size;
    m->blocks = (uint64_t)st->st_blocks;
    m->dev = (uint64_t)st->st_dev;
    m->mode = (uint32_t)st->st_mode;
    m->nlink = (uint32_t)st->st_nlink;
    m->uid = (uint32_t)st->st_uid;
    m->gid = (uint32_t)st->st_gid;
    m->rdev = (uint32_t)st->st_rdev;
    m->blksize = (uint32_t)st->st_blksize;
#if defined(__APPLE__)
    m->at = st->st_atimespec;
    m->mt = st->st_mtimespec;
    m->ct = st->st_ctimespec;
    m->bt = st->st_birthtimespec;
    m->has_bt = 1;
    m->flags = (uint32_t)st->st_flags;
#else
    m->at = st->st_atim;
    m->mt = st->st_mtim;
    m->ct = st->st_ctim;
    m->has_bt = 0;
#endif
}

static int do_lstat(const char *path, struct mstat *m)
{
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    mstat_from(m, &st);
    return 0;
}

/* ---- errno ------------------------------------------------------------------------------------------------------- */
int macfs_linux_errno(int e)
{
#if defined(__APPLE__)
    if (e >= 1 && e <= 34 && e != 11) return e;       /* EPERM..ERANGE are the same numbers */
    switch (e) {
    case 11: return 35;                               /* EDEADLK */
    case 35: return 11;                               /* EAGAIN */
    case 36: return 115;                              /* EINPROGRESS */
    case 37: return 114;                              /* EALREADY */
    case 45: return 95;                               /* ENOTSUP */
    case 48: return 98;                               /* EADDRINUSE */
    case 57: return 107;                              /* ENOTCONN */
    case 60: return 110;                              /* ETIMEDOUT */
    case 62: return 40;                               /* ELOOP */
    case 63: return 36;                               /* ENAMETOOLONG */
    case 66: return 39;                               /* ENOTEMPTY */
    case 69: return 122;                              /* EDQUOT */
    case 70: return 116;                              /* ESTALE */
    case 77: return 37;                               /* ENOLCK */
    case 78: return 38;                               /* ENOSYS */
    case 84: return 75;                               /* EOVERFLOW */
    case 89: return 125;                              /* ECANCELED */
    case 92: return 84;                               /* EILSEQ */
    case 93: return 61;                               /* ENOATTR -> ENODATA */
    case 102: return 95;                              /* EOPNOTSUPP */
    default: return LX_EIO;
    }
#else
    return e > 0 ? e : LX_EIO;
#endif
}

/* ---- server state ------------------------------------------------------------------------------------------------- */
struct mnode {
    uint64_t id, nlookup, dev;
    char *path;                  /* absolute Mac path */
    int exp;                     /* export index */
    uint32_t phash;
    struct mnode *inext, *pnext;
};

struct dent {
    char *name;
    struct mstat st;
    int have_st;
};
struct dsnap { struct dent *v; size_t n, cap; };

struct mhandle {
    uint32_t gen;
    int used, refs, closing, fd, exp, is_dir, is_root;
    uint64_t dev;
    char *path;
    struct dsnap snap;
    pthread_mutex_t mu;          /* serialises snapshot (re)builds of one directory handle */
};

#define DEV_CACHE 32
struct macfs_server {
    pthread_mutex_t mu;
    struct macfs_export ex[MACFS_MAX_EXPORTS];
    uint64_t ex_dev[MACFS_MAX_EXPORTS];
    int nex;
    struct macfs_server_opts o;
    /* nodes */
    struct mnode **ib, **pb;
    size_t cap, n;
    uint64_t next_id;
    /* handles */
    struct mhandle **h;
    size_t hcap;
    uint32_t hgen;
    /* mount verdicts */
    struct { uint64_t dev; int deny; } devc[DEV_CACHE];
    int ndevc;
    struct macfs_stats st;
    int wsm_ext;
};

static uint32_t hash_str(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static int tab_grow(struct macfs_server *s)
{
    size_t ncap = s->cap ? s->cap * 2 : 1024, i;
    struct mnode **ib = calloc(ncap, sizeof(*ib)), **pb = calloc(ncap, sizeof(*pb));
    if (!ib || !pb) { free(ib); free(pb); return -1; }
    for (i = 0; i < s->cap; i++) {
        struct mnode *n = s->ib[i];
        while (n) {
            struct mnode *nx = n->inext;
            size_t k = (size_t)(n->id & (ncap - 1));
            n->inext = ib[k]; ib[k] = n;
            n = nx;
        }
    }
    for (i = 0; i < s->cap; i++) {
        struct mnode *n = s->pb[i];
        while (n) {
            struct mnode *nx = n->pnext;
            size_t k = n->phash & (ncap - 1);
            n->pnext = pb[k]; pb[k] = n;
            n = nx;
        }
    }
    free(s->ib); free(s->pb);
    s->ib = ib; s->pb = pb; s->cap = ncap;
    return 0;
}

static struct mnode *node_by_id(struct macfs_server *s, uint64_t id)
{
    struct mnode *n;
    if (!s->cap) return NULL;
    for (n = s->ib[id & (s->cap - 1)]; n; n = n->inext) if (n->id == id) return n;
    return NULL;
}
static struct mnode *node_by_path(struct macfs_server *s, const char *path, uint32_t h)
{
    struct mnode *n;
    if (!s->cap) return NULL;
    for (n = s->pb[h & (s->cap - 1)]; n; n = n->pnext) if (n->phash == h && strcmp(n->path, path) == 0) return n;
    return NULL;
}
static void unlink_path(struct macfs_server *s, struct mnode *n)
{
    struct mnode **pp = &s->pb[n->phash & (s->cap - 1)];
    while (*pp && *pp != n) pp = &(*pp)->pnext;
    if (*pp) *pp = n->pnext;
}
static void node_free(struct macfs_server *s, struct mnode *n)
{
    struct mnode **pp = &s->ib[n->id & (s->cap - 1)];
    while (*pp && *pp != n) pp = &(*pp)->inext;
    if (*pp) *pp = n->inext;
    unlink_path(s, n);
    free(n->path);
    free(n);
    s->n--;
}

/* lock held. Adds one lookup reference to the node for `path` (creating it). Returns its id, 0 on allocation failure. */
static uint64_t node_ref(struct macfs_server *s, const char *path, int exp, uint64_t dev)
{
    uint32_t h = hash_str(path);
    struct mnode *n = node_by_path(s, path, h);
    if (n) { n->nlookup++; n->dev = dev; n->exp = exp; return n->id; }
    if (s->n + 1 > s->cap / 2 && tab_grow(s) != 0) return 0;
    n = calloc(1, sizeof(*n));
    if (!n) return 0;
    n->path = strdup(path);
    if (!n->path) { free(n); return 0; }
    n->id = s->next_id++;
    n->nlookup = 1;
    n->exp = exp;
    n->dev = dev;
    n->phash = h;
    n->inext = s->ib[n->id & (s->cap - 1)]; s->ib[n->id & (s->cap - 1)] = n;
    n->pnext = s->pb[h & (s->cap - 1)]; s->pb[h & (s->cap - 1)] = n;
    s->n++;
    return n->id;
}

/* Copies the path of a node (malloc). Returns 0, or a Linux errno. *exp: export index, -1 for the virtual root. */
static int node_get(struct macfs_server *s, uint64_t id, char **path, int *exp, uint64_t *dev)
{
    struct mnode *n;
    if (id == FUSE_ROOT_ID) { *path = NULL; *exp = -1; if (dev) *dev = 0; return 0; }
    pthread_mutex_lock(&s->mu);
    n = node_by_id(s, id);
    if (!n) { pthread_mutex_unlock(&s->mu); return LX_ENOENT; }
    *path = strdup(n->path);
    *exp = n->exp;
    if (dev) *dev = n->dev;
    pthread_mutex_unlock(&s->mu);
    return *path ? 0 : LX_ENOMEM;
}

/* Rename bookkeeping: every node at `from` or below moves to `to`; a node that was at `to` (replaced) dies. lock held. */
static void move_paths(struct macfs_server *s, const char *from, const char *to, int exp)
{
    size_t fl = strlen(from), tl = strlen(to), i;
    struct mnode **all;
    size_t cnt = 0;
    if (!s->cap) return;
    all = malloc(sizeof(*all) * (s->n + 1));
    if (!all) return;
    for (i = 0; i < s->cap; i++) {
        struct mnode *n;
        for (n = s->ib[i]; n; n = n->inext) {
            const char *p = n->path;
            if ((strncmp(p, from, fl) == 0 && (p[fl] == 0 || p[fl] == '/')) ||
                (strncmp(p, to, tl) == 0 && (p[tl] == 0 || p[tl] == '/')))
                all[cnt++] = n;
        }
    }
    for (i = 0; i < cnt; i++) {
        struct mnode *n = all[i];
        const char *p = n->path;
        unlink_path(s, n);
        if (strncmp(p, from, fl) == 0 && (p[fl] == 0 || p[fl] == '/')) {
            size_t rest = strlen(p + fl);
            char *np = malloc(tl + rest + 1);
            if (np) {
                memcpy(np, to, tl);
                memcpy(np + tl, p + fl, rest + 1);
                free(n->path);
                n->path = np;
                n->exp = exp;
            }
        } else {
            /* the old object at `to` (or below) is gone: give it an unreachable path so lookups never reuse it */
            char *np = malloc(strlen(p) + 32);
            if (np) { snprintf(np, strlen(p) + 32, "\x01" "dead%llu/%s", (unsigned long long)n->id, p); free(n->path); n->path = np; }
        }
        n->phash = hash_str(n->path);
        n->pnext = s->pb[n->phash & (s->cap - 1)];
        s->pb[n->phash & (s->cap - 1)] = n;
    }
    free(all);
}

/* ---- handles ----------------------------------------------------------------------------------------------------- */
/* Handle entries are allocated one by one and never move or get freed before the server is destroyed (they are reused),
 * so a pointer obtained by h_get() stays valid while the table grows. */
static uint64_t h_new(struct macfs_server *s, int fd, int is_dir, int exp, const char *path, uint64_t dev, int is_root)
{
    size_t i;
    struct mhandle *h;
    pthread_mutex_lock(&s->mu);
    for (i = 0; i < s->hcap; i++) if (!s->h[i]->used) break;
    if (i == s->hcap) {
        size_t ncap = s->hcap ? s->hcap * 2 : 64, k;
        struct mhandle **nh;
        if (ncap > 65536) { pthread_mutex_unlock(&s->mu); return 0; }
        nh = realloc(s->h, ncap * sizeof(*nh));
        if (!nh) { pthread_mutex_unlock(&s->mu); return 0; }
        s->h = nh;
        for (k = s->hcap; k < ncap; k++) {
            nh[k] = calloc(1, sizeof(struct mhandle));
            if (!nh[k]) break;
            nh[k]->fd = -1;
            pthread_mutex_init(&nh[k]->mu, NULL);
        }
        s->hcap = k;
        if (i >= s->hcap) { pthread_mutex_unlock(&s->mu); return 0; }
    }
    h = s->h[i];
    h->used = 1; h->refs = 1; h->closing = 0; h->fd = fd; h->is_dir = is_dir; h->exp = exp; h->dev = dev;
    h->is_root = is_root;
    h->path = path ? strdup(path) : NULL;
    h->snap.v = NULL; h->snap.n = h->snap.cap = 0;
    if (++s->hgen == 0) ++s->hgen;
    h->gen = s->hgen;
    s->st.handles++;
    pthread_mutex_unlock(&s->mu);
    return ((uint64_t)h->gen << 32) | (uint64_t)(i + 1);
}

static void snap_clear(struct dsnap *d)
{
    size_t i;
    for (i = 0; i < d->n; i++) free(d->v[i].name);
    free(d->v);
    d->v = NULL; d->n = d->cap = 0;
}

/* lock held */
static void h_destroy_locked(struct macfs_server *s, struct mhandle *h)
{
    if (h->fd >= 0) close(h->fd);
    free(h->path);
    snap_clear(&h->snap);
    h->used = 0; h->fd = -1; h->path = NULL;
    s->st.handles--;
}

static struct mhandle *h_get(struct macfs_server *s, uint64_t fh)
{
    size_t i = (size_t)(uint32_t)fh;
    struct mhandle *h;
    pthread_mutex_lock(&s->mu);
    if (i == 0 || i > s->hcap) { pthread_mutex_unlock(&s->mu); return NULL; }
    h = s->h[i - 1];
    if (!h->used || h->closing || h->gen != (uint32_t)(fh >> 32)) { pthread_mutex_unlock(&s->mu); return NULL; }
    h->refs++;
    pthread_mutex_unlock(&s->mu);
    return h;
}
static void h_put(struct macfs_server *s, struct mhandle *h)
{
    pthread_mutex_lock(&s->mu);
    if (--h->refs == 0 && h->closing) h_destroy_locked(s, h);
    pthread_mutex_unlock(&s->mu);
}
static void h_release(struct macfs_server *s, uint64_t fh)
{
    size_t i = (size_t)(uint32_t)fh;
    pthread_mutex_lock(&s->mu);
    if (i >= 1 && i <= s->hcap) {
        struct mhandle *h = s->h[i - 1];
        if (h->used && !h->closing && h->gen == (uint32_t)(fh >> 32)) {
            h->closing = 1;
            if (--h->refs == 0) h_destroy_locked(s, h);
        }
    }
    pthread_mutex_unlock(&s->mu);
}

/* ---- mounts ------------------------------------------------------------------------------------------------------ */
static int fs_denied_path(const char *path)
{
#if defined(__APPLE__)
    static const char *const deny[] = { "wsmfs", "nfs", "smbfs", "afpfs", "webdav", "autofs", "devfs", "fdesc", "ftp",
                                        "macfuse", "osxfuse", "fuse", "fusefs", "fuse-t", "cd9660", 0 };
    struct statfs sf;
    int i;
    if (statfs(path, &sf) != 0) return 1;
    for (i = 0; deny[i]; i++) if (strcmp(sf.f_fstypename, deny[i]) == 0) return 1;
    if (!(sf.f_flags & MNT_LOCAL)) return 1;
    return 0;
#else
    static const unsigned long deny[] = { 0x6969, 0x517B, 0xFF534D42ul, 0x65735546, 0x9fa0, 0x62656572, 0x1cd1, 0x0187, 0 };
    struct statfs sf;
    int i;
    if (statfs(path, &sf) != 0) return 1;
    for (i = 0; deny[i]; i++) if ((unsigned long)sf.f_type == deny[i]) return 1;
    return 0;
#endif
}
/* Another volume under `path` (dev differs from its parent's): may we enter it? */
static int mount_allowed(struct macfs_server *s, uint64_t dev, const char *path)
{
    int i, deny;
    if (s->o.cross_mounts) return 1;
    pthread_mutex_lock(&s->mu);
    for (i = 0; i < s->ndevc; i++) if (s->devc[i].dev == dev) { deny = s->devc[i].deny; pthread_mutex_unlock(&s->mu); return !deny; }
    pthread_mutex_unlock(&s->mu);
    deny = fs_denied_path(path);
    pthread_mutex_lock(&s->mu);
    if (s->ndevc < DEV_CACHE) { s->devc[s->ndevc].dev = dev; s->devc[s->ndevc].deny = deny; s->ndevc++; }
    pthread_mutex_unlock(&s->mu);
    return !deny;
}

/* ---- helpers ----------------------------------------------------------------------------------------------------- */
static int valid_name(const char *n, size_t len)
{
    if (len == 0 || len > FUSE_NAME_MAX) return 0;
    if (memchr(n, '/', len) || memchr(n, 0, len)) return 0;
    if ((len == 1 && n[0] == '.') || (len == 2 && n[0] == '.' && n[1] == '.')) return 0;
    return 1;
}
/* NUL-terminated string at arg within alen; returns its length or -1 */
static long cstr_len(const uint8_t *arg, size_t alen)
{
    const void *z = memchr(arg, 0, alen);
    return z ? (long)((const uint8_t *)z - arg) : -1;
}
static char *join(const char *dir, const char *name, size_t nlen)
{
    size_t dl = strlen(dir);
    int slash = dl > 0 && dir[dl - 1] == '/';
    char *p = malloc(dl + nlen + 2);
    if (!p) return NULL;
    memcpy(p, dir, dl);
    if (!slash) p[dl++] = '/';
    memcpy(p + dl, name, nlen);
    p[dl + nlen] = 0;
    return p;
}

static int can_write(const struct macfs_server *s, const struct mstat *m)
{
    if (s->o.uid == 0) return 1;
#if defined(__APPLE__)
    if (m->flags & (UF_IMMUTABLE | SF_IMMUTABLE)) return 0;
#endif
    if (m->uid == s->o.uid) return (m->mode & 0200) != 0;
    if (m->gid == s->o.gid) return (m->mode & 0020) != 0;
    return (m->mode & 0002) != 0;
}

static void fill_attr(const struct macfs_server *s, struct fuse_attr *a, const struct mstat *m, int exp)
{
    memset(a, 0, sizeof(*a));
    a->ino = m->ino;
    a->size = m->size;
    a->blocks = m->blocks;
    a->atime = (uint64_t)m->at.tv_sec; a->atimensec = (uint32_t)m->at.tv_nsec;
    a->mtime = (uint64_t)m->mt.tv_sec; a->mtimensec = (uint32_t)m->mt.tv_nsec;
    a->ctime = (uint64_t)m->ct.tv_sec; a->ctimensec = (uint32_t)m->ct.tv_nsec;
    a->mode = m->mode;
    a->nlink = m->nlink;
    a->uid = m->uid;
    a->gid = m->gid;
    a->rdev = m->rdev;
    a->blksize = m->blksize ? m->blksize : 4096;
    if ((exp >= 0 && s->ex[exp].read_only) || !can_write(s, m)) a->flags |= WSMFS_REV_AF_NOWRITE;
}
static void fill_attrx(struct wsmfs_rev_attrx *x, const struct mstat *m)
{
    memset(x, 0, sizeof(*x));
    if (m->has_bt && m->bt.tv_sec > 0) { x->crtime = (uint64_t)m->bt.tv_sec; x->crtimensec = (uint32_t)m->bt.tv_nsec; }
    else { x->crtime = (uint64_t)m->mt.tv_sec; x->crtimensec = (uint32_t)m->mt.tv_nsec; }
    x->bsd_flags = m->flags;
}
static void split_timeout(double t, uint64_t *sec, uint32_t *nsec)
{
    if (t < 0) t = 0;
    *sec = (uint64_t)t;
    *nsec = (uint32_t)((t - (double)*sec) * 1e9);
}
static void fill_entry(struct macfs_server *s, struct fuse_entry_out *e, uint64_t id, const struct mstat *m, int exp)
{
    memset(e, 0, sizeof(*e));
    e->nodeid = id;
    split_timeout(s->o.attr_timeout_s, &e->entry_valid, &e->entry_valid_nsec);
    split_timeout(s->o.attr_timeout_s, &e->attr_valid, &e->attr_valid_nsec);
    fill_attr(s, &e->attr, m, exp);
}

static void root_stat(struct mstat *m)
{
    memset(m, 0, sizeof(*m));
    m->ino = 1;
    m->mode = S_IFDIR | 0555;
    m->nlink = 2;
    m->blksize = 4096;
}

/* ---- replies ----------------------------------------------------------------------------------------------------- */
static size_t reply_hdr(uint8_t *rsp, size_t cap, uint64_t unique, int err, size_t payload)
{
    struct fuse_out_header oh;
    if (cap < sizeof(oh)) return 0;
    if (sizeof(oh) + payload > cap) { err = LX_ERANGE; payload = 0; }
    oh.len = (uint32_t)(sizeof(oh) + (err ? 0 : payload));
    oh.error = err ? -err : 0;
    oh.unique = unique;
    memcpy(rsp, &oh, sizeof(oh));
    return oh.len;
}
static size_t reply_err(struct macfs_server *s, uint8_t *rsp, size_t cap, uint64_t unique, int err)
{
    pthread_mutex_lock(&s->mu);
    s->st.errors++;
    pthread_mutex_unlock(&s->mu);
    return reply_hdr(rsp, cap, unique, err, 0);
}
static size_t reply_data(uint8_t *rsp, size_t cap, uint64_t unique, const void *p, size_t n)
{
    if (sizeof(struct fuse_out_header) + n > cap) return reply_hdr(rsp, cap, unique, LX_ERANGE, 0);
    if (n) memcpy(rsp + sizeof(struct fuse_out_header), p, n);
    return reply_hdr(rsp, cap, unique, 0, n);
}

/* ---- export resolution ------------------------------------------------------------------------------------------- */
static int export_by_name(struct macfs_server *s, const char *name, size_t len)
{
    int i;
    for (i = 0; i < s->nex; i++)
        if (strlen(s->ex[i].name) == len && memcmp(s->ex[i].name, name, len) == 0) return i;
    return -1;
}

/* Looks up one child; on success *out_path (malloc), *m, *exp, *dev are set. Returns 0 or a Linux errno. */
static int lookup_child(struct macfs_server *s, const char *dir, int dexp, uint64_t ddev, const char *name, size_t len,
                        char **out_path, struct mstat *m, int *exp)
{
    char *p;
    if (!valid_name(name, len)) return LX_ENOENT;
    if (!dir) {
        int i = export_by_name(s, name, len);
        if (i < 0) return LX_ENOENT;
        p = strdup(s->ex[i].path);
        if (!p) return LX_ENOMEM;
        {
            struct stat st;
            if (stat(p, &st) != 0) { int e = errno; free(p); return macfs_linux_errno(e); }
            mstat_from(m, &st);
        }
        *exp = i;
        *out_path = p;
        return 0;
    }
    p = join(dir, name, len);
    if (!p) return LX_ENOMEM;
    if (do_lstat(p, m) != 0) { int e = errno; free(p); return macfs_linux_errno(e); }
    if (S_ISDIR(m->mode) && ddev && m->dev != ddev && !mount_allowed(s, m->dev, p)) { free(p); return LX_ENOENT; }
    *exp = dexp;
    *out_path = p;
    return 0;
}

static size_t reply_entry(struct macfs_server *s, uint8_t *rsp, size_t cap, uint64_t unique, const char *path,
                          const struct mstat *m, int exp, int with_x)
{
    struct fuse_entry_out e;
    struct wsmfs_rev_attrx x;
    uint64_t id;
    pthread_mutex_lock(&s->mu);
    id = node_ref(s, path, exp, m->dev);
    pthread_mutex_unlock(&s->mu);
    if (!id) return reply_err(s, rsp, cap, unique, LX_ENOMEM);
    fill_entry(s, &e, id, m, exp);
    if (!with_x) return reply_data(rsp, cap, unique, &e, sizeof(e));
    if (sizeof(struct fuse_out_header) + sizeof(e) + sizeof(x) > cap) return reply_hdr(rsp, cap, unique, LX_ERANGE, 0);
    fill_attrx(&x, m);
    memcpy(rsp + sizeof(struct fuse_out_header), &e, sizeof(e));
    memcpy(rsp + sizeof(struct fuse_out_header) + sizeof(e), &x, sizeof(x));
    return reply_hdr(rsp, cap, unique, 0, sizeof(e) + sizeof(x));
}

/* ---- directory snapshots ----------------------------------------------------------------------------------------- */
static int snap_add(struct dsnap *d, const char *name, size_t len, const struct mstat *m)
{
    struct dent *e;
    if (d->n == d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 64;
        struct dent *nv = realloc(d->v, nc * sizeof(*nv));
        if (!nv) return -1;
        d->v = nv; d->cap = nc;
    }
    e = &d->v[d->n];
    e->name = malloc(len + 1);
    if (!e->name) return -1;
    memcpy(e->name, name, len);
    e->name[len] = 0;
    if (m) { e->st = *m; e->have_st = 1; } else { memset(&e->st, 0, sizeof(e->st)); e->have_st = 0; }
    d->n++;
    return 0;
}

#if defined(__APPLE__)
/* Bulk listing: one getattrlistbulk() call returns names and attributes of many entries (no stat per file). Returns 0,
 * or -1 with errno (the caller then falls back to readdir + fstatat). */
static int snap_bulk(int dirfd, struct dsnap *d)
{
    struct attrlist al;
    char *buf;
    const size_t bufsz = 256 * 1024;
    int fd;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_ERROR | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE |
                    ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID |
                    ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID;
    al.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE | ATTR_FILE_DATALENGTH;
    buf = malloc(bufsz);
    if (!buf) { errno = ENOMEM; return -1; }
    fd = dup(dirfd);
    if (fd < 0) { free(buf); return -1; }
    lseek(fd, 0, SEEK_SET);
    for (;;) {
        int cnt = getattrlistbulk(fd, &al, buf, bufsz, 0), i;
        char *p = buf;
        if (cnt < 0) { int e = errno; close(fd); free(buf); errno = e; return -1; }
        if (cnt == 0) break;
        for (i = 0; i < cnt; i++) {
            char *ent = p, *f;
            uint32_t len, err = 0;
            attribute_set_t ret;
            attrreference_t nref = { 0, 0 };
            const char *name = NULL;
            uint32_t type = 0, mask = 0, flags = 0, nlink = 1;
            uid_t uid = 0; gid_t gid = 0; dev_t dev = 0;
            struct timespec ct0 = { 0, 0 }, mt = ct0, cht = ct0, at = ct0;
            uint64_t fileid = 0;
            off_t alloc = 0, datalen = 0;
            struct mstat m;
            memcpy(&len, ent, 4);
            if (len < 4 || (size_t)(ent - buf) + len > bufsz) { close(fd); free(buf); errno = EIO; return -1; }
            f = ent + 4;
            memcpy(&ret, f, sizeof(ret)); f += sizeof(ret);
            if (ret.commonattr & ATTR_CMN_ERROR) { memcpy(&err, f, 4); f += 4; }
            if (ret.commonattr & ATTR_CMN_NAME) { memcpy(&nref, f, sizeof(nref)); name = f + nref.attr_dataoffset; f += sizeof(nref); }
            if (ret.commonattr & ATTR_CMN_DEVID) { memcpy(&dev, f, sizeof(dev)); f += sizeof(dev); }
            if (ret.commonattr & ATTR_CMN_OBJTYPE) { memcpy(&type, f, 4); f += 4; }
            if (ret.commonattr & ATTR_CMN_CRTIME) { memcpy(&ct0, f, sizeof(ct0)); f += sizeof(ct0); }
            if (ret.commonattr & ATTR_CMN_MODTIME) { memcpy(&mt, f, sizeof(mt)); f += sizeof(mt); }
            if (ret.commonattr & ATTR_CMN_CHGTIME) { memcpy(&cht, f, sizeof(cht)); f += sizeof(cht); }
            if (ret.commonattr & ATTR_CMN_ACCTIME) { memcpy(&at, f, sizeof(at)); f += sizeof(at); }
            if (ret.commonattr & ATTR_CMN_OWNERID) { memcpy(&uid, f, sizeof(uid)); f += sizeof(uid); }
            if (ret.commonattr & ATTR_CMN_GRPID) { memcpy(&gid, f, sizeof(gid)); f += sizeof(gid); }
            if (ret.commonattr & ATTR_CMN_ACCESSMASK) { memcpy(&mask, f, 4); f += 4; }
            if (ret.commonattr & ATTR_CMN_FLAGS) { memcpy(&flags, f, 4); f += 4; }
            if (ret.commonattr & ATTR_CMN_FILEID) { memcpy(&fileid, f, 8); f += 8; }
            if (ret.fileattr & ATTR_FILE_LINKCOUNT) { memcpy(&nlink, f, 4); f += 4; }
            if (ret.fileattr & ATTR_FILE_ALLOCSIZE) { memcpy(&alloc, f, sizeof(alloc)); f += sizeof(alloc); }
            if (ret.fileattr & ATTR_FILE_DATALENGTH) { memcpy(&datalen, f, sizeof(datalen)); f += sizeof(datalen); }
            p = ent + len;
            if (!name || name < ent || name >= ent + len) continue;
            if ((size_t)(ent + len - name) < nref.attr_length || nref.attr_length < 1) continue;
            if (err) {
                /* attributes unreadable (e.g. a privacy-protected item): keep the name, the server stats it on lookup */
                if (snap_add(d, name, strnlen(name, nref.attr_length), NULL) != 0) { close(fd); free(buf); errno = ENOMEM; return -1; }
                continue;
            }
            memset(&m, 0, sizeof(m));
            m.ino = fileid;
            m.size = (uint64_t)datalen;
            m.blocks = (uint64_t)alloc / 512;
            m.dev = (uint64_t)(uint32_t)dev;
            m.at = at; m.mt = mt; m.ct = cht; m.bt = ct0; m.has_bt = 1;
            m.uid = uid; m.gid = gid; m.flags = flags; m.nlink = nlink; m.blksize = 4096;
            m.mode = mask & 07777;
            switch (type) {
            case VREG: m.mode |= S_IFREG; break;
            case VDIR: m.mode |= S_IFDIR; m.nlink = 2; break;
            case VLNK: m.mode |= S_IFLNK; break;
            case VFIFO: m.mode |= S_IFIFO; break;
            case VSOCK: m.mode |= S_IFSOCK; break;
            case VCHR: m.mode |= S_IFCHR; break;
            case VBLK: m.mode |= S_IFBLK; break;
            default: m.mode |= S_IFREG; break;
            }
            if (snap_add(d, name, strnlen(name, nref.attr_length), &m) != 0) { close(fd); free(buf); errno = ENOMEM; return -1; }
        }
    }
    close(fd);
    free(buf);
    return 0;
}
#endif

static int snap_build(struct macfs_server *s, struct mhandle *h)
{
    DIR *dp;
    struct dirent *de;
    int fd;
    snap_clear(&h->snap);
    if (h->is_root) {
        int i;
        for (i = 0; i < s->nex; i++) {
            struct stat st;
            struct mstat m;
            if (stat(s->ex[i].path, &st) != 0) continue;     /* an export that is gone is simply not listed */
            mstat_from(&m, &st);
            if (snap_add(&h->snap, s->ex[i].name, strlen(s->ex[i].name), &m) != 0) return LX_ENOMEM;
        }
        return 0;
    }
#if defined(__APPLE__)
    if (!getenv("WSM_MACFS_NO_BULK") && snap_bulk(h->fd, &h->snap) == 0) goto filter;
    snap_clear(&h->snap);
#endif
    fd = dup(h->fd);
    if (fd < 0) return macfs_linux_errno(errno);
    lseek(fd, 0, SEEK_SET);
    dp = fdopendir(fd);
    if (!dp) { int e = errno; close(fd); return macfs_linux_errno(e); }
    rewinddir(dp);
    while ((de = readdir(dp)) != NULL) {
        struct stat st;
        struct mstat m;
        size_t len = strlen(de->d_name);
        if (!valid_name(de->d_name, len)) continue;
        if (fstatat(h->fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (snap_add(&h->snap, de->d_name, len, NULL) != 0) { closedir(dp); return LX_ENOMEM; }
            continue;
        }
        mstat_from(&m, &st);
        if (snap_add(&h->snap, de->d_name, len, &m) != 0) { closedir(dp); return LX_ENOMEM; }
    }
    closedir(dp);
#if defined(__APPLE__)
filter:
#endif
    /* Hide other volumes mounted here that we must not enter (wsmfs, network, autofs, devfs). */
    {
        size_t i, k = 0;
        for (i = 0; i < h->snap.n; i++) {
            struct dent *e = &h->snap.v[i];
            int keep = 1;
            if (e->have_st && S_ISDIR(e->st.mode) && h->dev && e->st.dev != h->dev && h->path) {
                char *p = join(h->path, e->name, strlen(e->name));
                keep = p && mount_allowed(s, e->st.dev, p);
                free(p);
            }
            if (keep) h->snap.v[k++] = *e; else free(e->name);
        }
        h->snap.n = k;
    }
    return 0;
}

/* ---- request dispatch -------------------------------------------------------------------------------------------- */
#define OH sizeof(struct fuse_out_header)

static int native_open_flags(uint32_t lx)
{
    int f = 0;
    switch (lx & LX_O_ACCMODE) { case 0: f = O_RDONLY; break; case 1: f = O_WRONLY; break; default: f = O_RDWR; break; }
    if (lx & LX_O_TRUNC) f |= O_TRUNC;
    if (lx & LX_O_APPEND) f |= O_APPEND;
    if (lx & LX_O_EXCL) f |= O_EXCL;
    return f | O_NOFOLLOW | O_CLOEXEC;
}

static size_t do_readdir(struct macfs_server *s, const struct fuse_in_header *ih, const uint8_t *arg, size_t alen,
                         uint8_t *rsp, size_t cap, int mode /* 0 plain, 1 plus, 2 x */)
{
    struct fuse_read_in in;
    struct mhandle *h;
    size_t off = OH, limit, i;
    if (alen < sizeof(in)) return reply_err(s, rsp, cap, ih->unique, LX_EINVAL);
    memcpy(&in, arg, sizeof(in));
    h = h_get(s, in.fh);
    if (!h || !h->is_dir) { if (h) h_put(s, h); return reply_err(s, rsp, cap, ih->unique, LX_EBADF); }
    limit = in.size < cap - OH ? in.size : cap - OH;
    pthread_mutex_lock(&h->mu);
    if (in.offset == 0 || !h->snap.v) {
        int e = snap_build(s, h);
        if (e) { pthread_mutex_unlock(&h->mu); h_put(s, h); return reply_err(s, rsp, cap, ih->unique, e); }
    }
    for (i = (size_t)in.offset; i < h->snap.n; i++) {
        struct dent *e = &h->snap.v[i];
        size_t nl = strlen(e->name);
        size_t rec = FUSE_DIRENT_ALIGN(sizeof(struct fuse_dirent) + nl);
        size_t pre = mode == 1 ? sizeof(struct fuse_entry_out) : mode == 2 ? sizeof(struct fuse_entry_out) + sizeof(struct wsmfs_rev_attrx) : 0;
        struct fuse_dirent d;
        struct mstat m;
        if (off - OH + pre + rec > limit) break;
        if (!e->have_st) {
            /* unreadable attributes: stat it now (it may fail again: then it is listed as a plain file) */
            char *p = h->path ? join(h->path, e->name, nl) : NULL;
            if (p && do_lstat(p, &m) == 0) { e->st = m; e->have_st = 1; }
            free(p);
        }
        if (e->have_st) m = e->st; else { memset(&m, 0, sizeof(m)); m.mode = S_IFREG; m.nlink = 1; }
        if (mode) {
            struct fuse_entry_out eo;
            int exp = h->is_root ? export_by_name(s, e->name, nl) : h->exp;
            uint64_t id = 0;
            if (mode == 1) {
                char *p = h->is_root ? (exp >= 0 ? strdup(s->ex[exp].path) : NULL) : join(h->path, e->name, nl);
                if (p) {
                    pthread_mutex_lock(&s->mu);
                    id = node_ref(s, p, exp, m.dev);
                    pthread_mutex_unlock(&s->mu);
                    free(p);
                }
                if (!id) continue;
            }
            fill_entry(s, &eo, id, &m, exp);
            memcpy(rsp + off, &eo, sizeof(eo));
            off += sizeof(eo);
            if (mode == 2) {
                struct wsmfs_rev_attrx x;
                fill_attrx(&x, &m);
                memcpy(rsp + off, &x, sizeof(x));
                off += sizeof(x);
            }
        }
        d.ino = m.ino;
        d.off = i + 1;
        d.namelen = (uint32_t)nl;
        d.type = (m.mode & S_IFMT) >> 12;
        memcpy(rsp + off, &d, sizeof(d));
        memcpy(rsp + off + sizeof(d), e->name, nl);
        memset(rsp + off + sizeof(d) + nl, 0, rec - sizeof(d) - nl);
        off += rec;
    }
    pthread_mutex_unlock(&h->mu);
    h_put(s, h);
    return reply_hdr(rsp, cap, ih->unique, 0, off - OH);
}

static int set_times(const char *path, int fd, const struct fuse_setattr_in *sa)
{
    struct timespec ts[2];
    ts[0].tv_sec = 0; ts[0].tv_nsec = UTIME_OMIT;
    ts[1] = ts[0];
    if (sa->valid & FATTR_ATIME) {
        if (sa->valid & FATTR_ATIME_NOW) ts[0].tv_nsec = UTIME_NOW;
        else { ts[0].tv_sec = (time_t)sa->atime; ts[0].tv_nsec = sa->atimensec; }
    }
    if (sa->valid & FATTR_MTIME) {
        if (sa->valid & FATTR_MTIME_NOW) ts[1].tv_nsec = UTIME_NOW;
        else { ts[1].tv_sec = (time_t)sa->mtime; ts[1].tv_nsec = sa->mtimensec; }
    }
    if (fd >= 0) return futimens(fd, ts);
    return utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

static int set_crtime_flags(const char *path, const struct fuse_setattr_in *sa)
{
#if defined(__APPLE__)
    if (sa->valid & WSMFS_REV_FATTR_CRTIME) {
        struct attrlist al;
        struct timespec ts;
        memset(&al, 0, sizeof(al));
        al.bitmapcount = ATTR_BIT_MAP_COUNT;
        al.commonattr = ATTR_CMN_CRTIME;
        ts.tv_sec = (time_t)sa->ctime;
        ts.tv_nsec = sa->ctimensec;
        if (setattrlist(path, &al, &ts, sizeof(ts), FSOPT_NOFOLLOW) != 0) return -1;
    }
    if (sa->valid & WSMFS_REV_FATTR_FLAGS) {
        struct stat st;
        uint32_t nf;
        if (lstat(path, &st) != 0) return -1;
        nf = (st.st_flags & ~(uint32_t)UF_HIDDEN) | (sa->unused4 & UF_HIDDEN);   /* only "hidden" is settable */
        if (nf != st.st_flags && lchflags(path, nf) != 0) return -1;
    }
#else
    (void)path; (void)sa;
#endif
    return 0;
}

static size_t handle_req(struct macfs_server *s, const struct fuse_in_header *ih, const uint8_t *arg, size_t alen,
                         uint8_t *rsp, size_t cap)
{
    char *path = NULL;
    int exp = -1, e;
    uint64_t dev = 0;
    size_t r;
#define FAIL(err) do { r = reply_err(s, rsp, cap, ih->unique, (err)); goto out; } while (0)
#define NODE() do { e = node_get(s, ih->nodeid, &path, &exp, &dev); if (e) FAIL(e); } while (0)
#define RO() (exp < 0 || s->ex[exp].read_only)

    switch (ih->opcode) {
    case FUSE_INIT: {
        struct fuse_init_in36 in;
        struct fuse_init_out o;
        memset(&in, 0, sizeof(in));
        if (alen < 16) FAIL(LX_EINVAL);
        memcpy(&in, arg, alen < sizeof(in) ? alen : sizeof(in));
        if (in.major != 7) FAIL(LX_EINVAL);
        memset(&o, 0, sizeof(o));
        o.major = 7;
        o.minor = in.minor < 31 ? in.minor : 31;
        o.max_readahead = in.max_readahead;
        o.flags = in.flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_DO_READDIRPLUS | FUSE_MAX_PAGES);
        o.max_background = 64;
        o.congestion_threshold = 48;
        o.max_write = 1024u * 1024u;
        o.time_gran = 1;
        o.max_pages = 256;
        if (alen >= 20 && (in.flags2 & WSMFS_REV_INIT_WSM)) { o.flags2 = WSMFS_REV_INIT_WSM; __atomic_store_n(&s->wsm_ext, 1, __ATOMIC_RELAXED); }
        r = reply_data(rsp, cap, ih->unique, &o, sizeof(o));
        goto out;
    }
    case FUSE_DESTROY: r = reply_hdr(rsp, cap, ih->unique, 0, 0); goto out;
    case FUSE_INTERRUPT: r = 0; goto out;
    case FUSE_FORGET: case FUSE_BATCH_FORGET: {
        pthread_mutex_lock(&s->mu);
        if (ih->opcode == FUSE_FORGET && alen >= sizeof(struct fuse_forget_in)) {
            struct fuse_forget_in f;
            struct mnode *n = node_by_id(s, ih->nodeid);
            memcpy(&f, arg, sizeof(f));
            if (n) { n->nlookup = n->nlookup > f.nlookup ? n->nlookup - f.nlookup : 0; if (!n->nlookup) node_free(s, n); }
        } else if (ih->opcode == FUSE_BATCH_FORGET && alen >= sizeof(struct fuse_batch_forget_in)) {
            struct fuse_batch_forget_in b;
            uint32_t i;
            memcpy(&b, arg, sizeof(b));
            for (i = 0; i < b.count && sizeof(b) + (size_t)(i + 1) * sizeof(struct fuse_forget_one) <= alen; i++) {
                struct fuse_forget_one o;
                struct mnode *n;
                memcpy(&o, arg + sizeof(b) + (size_t)i * sizeof(o), sizeof(o));
                n = node_by_id(s, o.nodeid);
                if (n) { n->nlookup = n->nlookup > o.nlookup ? n->nlookup - o.nlookup : 0; if (!n->nlookup) node_free(s, n); }
            }
        }
        pthread_mutex_unlock(&s->mu);
        r = 0;
        goto out;
    }
    case FUSE_LOOKUP: case WSMFS_REV_OP_LOOKUP_PATH: {
        long nl = cstr_len(arg, alen);
        const char *name = (const char *)arg;
        char *child = NULL;
        struct mstat m;
        int cexp;
        if (nl < 0) FAIL(LX_EINVAL);
        NODE();
        /* the start node must be a real directory: a lookup below a symlink node would let the kernel follow it (out of
         * the export, past the mount check) */
        if (path && (ih->opcode == FUSE_LOOKUP || nl > 0)) {
            if (do_lstat(path, &m) != 0) FAIL(macfs_linux_errno(errno));
            if (!S_ISDIR(m.mode)) FAIL(LX_ENOTDIR);
        }
        if (ih->opcode == FUSE_LOOKUP) {
            e = lookup_child(s, path, exp, dev, name, (size_t)nl, &child, &m, &cexp);
            if (e) FAIL(e);
            r = reply_entry(s, rsp, cap, ih->unique, child, &m, cexp, 0);
            free(child);
            goto out;
        }
        /* LOOKUP_PATH: walk the components; intermediate ones must be directories */
        {
            const char *p = name, *end = name + nl;
            char *cur = path;
            int cexp2 = exp;
            uint64_t cdev = dev;
            path = NULL;
            if (nl == 0) {
                if (!cur) { root_stat(&m); free(cur); r = 0; goto root_entry; }
                if (do_lstat(cur, &m) != 0) { e = errno; free(cur); FAIL(macfs_linux_errno(e)); }
                r = reply_entry(s, rsp, cap, ih->unique, cur, &m, cexp2, 1);
                free(cur);
                goto out;
            }
            for (;;) {
                const char *slash = memchr(p, '/', (size_t)(end - p));
                size_t clen = slash ? (size_t)(slash - p) : (size_t)(end - p);
                char *next = NULL;
                e = lookup_child(s, cur, cexp2, cdev, p, clen, &next, &m, &cexp2);
                free(cur);
                if (e) FAIL(e);
                cur = next;
                cdev = m.dev;
                if (!slash) break;
                if (!S_ISDIR(m.mode)) { free(cur); FAIL(LX_ENOTDIR); }
                p = slash + 1;
            }
            r = reply_entry(s, rsp, cap, ih->unique, cur, &m, cexp2, 1);
            free(cur);
            goto out;
        root_entry:
            {
                struct fuse_entry_out eo;
                struct wsmfs_rev_attrx x;
                fill_entry(s, &eo, FUSE_ROOT_ID, &m, -1);
                fill_attrx(&x, &m);
                if (OH + sizeof(eo) + sizeof(x) > cap) FAIL(LX_ERANGE);
                memcpy(rsp + OH, &eo, sizeof(eo));
                memcpy(rsp + OH + sizeof(eo), &x, sizeof(x));
                r = reply_hdr(rsp, cap, ih->unique, 0, sizeof(eo) + sizeof(x));
                goto out;
            }
        }
    }
    case FUSE_GETATTR: case WSMFS_REV_OP_GETATTRX: {
        struct fuse_attr_out ao;
        struct mstat m;
        int done = 0;
        NODE();
        if (alen >= sizeof(struct fuse_getattr_in)) {
            struct fuse_getattr_in gi;
            memcpy(&gi, arg, sizeof(gi));
            if (gi.getattr_flags & GETATTR_FH) {
                struct mhandle *h = h_get(s, gi.fh);
                if (h && h->fd >= 0) {
                    struct stat st;
                    if (fstat(h->fd, &st) == 0) { mstat_from(&m, &st); done = 1; }
                }
                if (h) h_put(s, h);
            }
        }
        if (!done) {
            if (!path) root_stat(&m);
            else if (do_lstat(path, &m) != 0) FAIL(macfs_linux_errno(errno));
        }
        memset(&ao, 0, sizeof(ao));
        split_timeout(s->o.attr_timeout_s, &ao.attr_valid, &ao.attr_valid_nsec);
        fill_attr(s, &ao.attr, &m, exp);
        if (ih->opcode == FUSE_GETATTR) { r = reply_data(rsp, cap, ih->unique, &ao, sizeof(ao)); goto out; }
        {
            struct wsmfs_rev_attrx x;
            fill_attrx(&x, &m);
            if (OH + sizeof(ao) + sizeof(x) > cap) FAIL(LX_ERANGE);
            memcpy(rsp + OH, &ao, sizeof(ao));
            memcpy(rsp + OH + sizeof(ao), &x, sizeof(x));
            r = reply_hdr(rsp, cap, ih->unique, 0, sizeof(ao) + sizeof(x));
            goto out;
        }
    }
    case FUSE_SETATTR: {
        struct fuse_setattr_in sa;
        struct fuse_attr_out ao;
        struct mstat m;
        struct mhandle *h = NULL;
        int fd = -1;
        if (alen < sizeof(sa)) FAIL(LX_EINVAL);
        memcpy(&sa, arg, sizeof(sa));
        NODE();
        if (!path) FAIL(LX_EPERM);
        if (RO()) FAIL(LX_EROFS);
        if (sa.valid & FATTR_FH) { h = h_get(s, sa.fh); if (h && h->fd >= 0 && !h->is_dir) fd = h->fd; }
        e = 0;
        if (!e && (sa.valid & FATTR_MODE) && (fd >= 0 ? fchmod(fd, (mode_t)(sa.mode & 07777)) : chmod(path, (mode_t)(sa.mode & 07777))) != 0) e = errno;
        if (!e && (sa.valid & FATTR_SIZE) && (fd >= 0 ? ftruncate(fd, (off_t)sa.size) : truncate(path, (off_t)sa.size)) != 0) e = errno;
        if (!e && (sa.valid & (FATTR_ATIME | FATTR_MTIME)) && set_times(path, fd, &sa) != 0) e = errno;
        if (!e && (sa.valid & (WSMFS_REV_FATTR_CRTIME | WSMFS_REV_FATTR_FLAGS)) && set_crtime_flags(path, &sa) != 0) e = errno;
        /* FATTR_UID / FATTR_GID: ignored (Windows has no POSIX owner to give) */
        if (h) h_put(s, h);
        if (e) FAIL(macfs_linux_errno(e));
        if (do_lstat(path, &m) != 0) FAIL(macfs_linux_errno(errno));
        memset(&ao, 0, sizeof(ao));
        split_timeout(s->o.attr_timeout_s, &ao.attr_valid, &ao.attr_valid_nsec);
        fill_attr(s, &ao.attr, &m, exp);
        r = reply_data(rsp, cap, ih->unique, &ao, sizeof(ao));
        goto out;
    }
    case FUSE_OPEN: case FUSE_OPENDIR: {
        struct fuse_open_in oi;
        struct fuse_open_out oo;
        uint64_t fh;
        int fd = -1;
        if (alen < sizeof(oi)) FAIL(LX_EINVAL);
        memcpy(&oi, arg, sizeof(oi));
        NODE();
        if (ih->opcode == FUSE_OPENDIR) {
            if (path) {
                struct stat st;
                fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) FAIL(macfs_linux_errno(errno));
                if (fstat(fd, &st) == 0) dev = (uint64_t)st.st_dev;
            }
            fh = h_new(s, fd, 1, exp, path, dev, path == NULL);
        } else {
            int nf;
            if (!path) FAIL(LX_EISDIR);
            if ((oi.flags & LX_O_ACCMODE) != 0 && RO()) FAIL(LX_EROFS);
            if ((oi.flags & LX_O_TRUNC) && RO()) FAIL(LX_EROFS);
            nf = native_open_flags(oi.flags);
            fd = open(path, nf);
            if (fd < 0) FAIL(macfs_linux_errno(errno));
            fh = h_new(s, fd, 0, exp, path, dev, 0);
        }
        if (!fh) { if (fd >= 0) close(fd); FAIL(LX_ENOMEM); }
        memset(&oo, 0, sizeof(oo));
        oo.fh = fh;
        r = reply_data(rsp, cap, ih->unique, &oo, sizeof(oo));
        goto out;
    }
    case FUSE_CREATE: case FUSE_MKDIR: case FUSE_UNLINK: case FUSE_RMDIR: case FUSE_SYMLINK: {
        size_t skip = ih->opcode == FUSE_CREATE ? sizeof(struct fuse_create_in) : ih->opcode == FUSE_MKDIR ? sizeof(struct fuse_mkdir_in) : 0;
        const char *name = (const char *)arg + skip;
        long nl;
        char *child;
        struct mstat m;
        if (alen < skip) FAIL(LX_EINVAL);
        nl = cstr_len(arg + skip, alen - skip);
        if (nl < 0 || !valid_name(name, (size_t)nl)) FAIL(LX_EINVAL);
        NODE();
        if (!path) FAIL(LX_EACCES);          /* the export list itself cannot be changed from Windows */
        if (RO()) FAIL(LX_EROFS);
        child = join(path, name, (size_t)nl);
        if (!child) FAIL(LX_ENOMEM);
        if (ih->opcode == FUSE_UNLINK || ih->opcode == FUSE_RMDIR) {
            int rc = ih->opcode == FUSE_UNLINK ? unlink(child) : rmdir(child);
            e = errno;
            free(child);
            if (rc != 0) FAIL(macfs_linux_errno(e));
            r = reply_hdr(rsp, cap, ih->unique, 0, 0);
            goto out;
        }
        if (ih->opcode == FUSE_MKDIR) {
            struct fuse_mkdir_in mi;
            memcpy(&mi, arg, sizeof(mi));
            if (mkdir(child, (mode_t)(mi.mode & ~mi.umask & 07777)) != 0) { e = errno; free(child); FAIL(macfs_linux_errno(e)); }
        } else if (ih->opcode == FUSE_SYMLINK) {
            const char *target = name + nl + 1;
            long tl = (size_t)nl + 1 < alen ? cstr_len((const uint8_t *)target, alen - (size_t)nl - 1) : -1;
            if (tl <= 0 || tl > 4095) { free(child); FAIL(LX_EINVAL); }
            if (symlink(target, child) != 0) { e = errno; free(child); FAIL(macfs_linux_errno(e)); }
        } else {
            struct fuse_create_in ci;
            struct fuse_entry_out eo;
            struct fuse_open_out oo;
            uint64_t id, fh;
            int fd;
            memcpy(&ci, arg, sizeof(ci));
            fd = open(child, native_open_flags(ci.flags) | O_CREAT, (mode_t)(ci.mode & ~ci.umask & 07777));
            if (fd < 0) { e = errno; free(child); FAIL(macfs_linux_errno(e)); }
            {
                struct stat st;
                if (fstat(fd, &st) != 0) { e = errno; close(fd); free(child); FAIL(macfs_linux_errno(e)); }
                mstat_from(&m, &st);
            }
            fh = h_new(s, fd, 0, exp, child, m.dev, 0);
            if (!fh) { close(fd); free(child); FAIL(LX_ENOMEM); }
            pthread_mutex_lock(&s->mu);
            id = node_ref(s, child, exp, m.dev);
            pthread_mutex_unlock(&s->mu);
            free(child);
            if (!id) { h_release(s, fh); FAIL(LX_ENOMEM); }
            if (OH + sizeof(eo) + sizeof(oo) > cap) FAIL(LX_ERANGE);
            fill_entry(s, &eo, id, &m, exp);
            memset(&oo, 0, sizeof(oo));
            oo.fh = fh;
            memcpy(rsp + OH, &eo, sizeof(eo));
            memcpy(rsp + OH + sizeof(eo), &oo, sizeof(oo));
            r = reply_hdr(rsp, cap, ih->unique, 0, sizeof(eo) + sizeof(oo));
            goto out;
        }
        if (do_lstat(child, &m) != 0) { e = errno; free(child); FAIL(macfs_linux_errno(e)); }
        r = reply_entry(s, rsp, cap, ih->unique, child, &m, exp, 0);
        free(child);
        goto out;
    }
    case FUSE_LINK: {
        struct fuse_link_in li;
        long nl;
        char *src = NULL, *child;
        int sexp;
        struct mstat m;
        if (alen < sizeof(li)) FAIL(LX_EINVAL);
        memcpy(&li, arg, sizeof(li));
        nl = cstr_len(arg + sizeof(li), alen - sizeof(li));
        if (nl < 0 || !valid_name((const char *)arg + sizeof(li), (size_t)nl)) FAIL(LX_EINVAL);
        NODE();
        if (!path) FAIL(LX_EACCES);
        if (RO()) FAIL(LX_EROFS);
        e = node_get(s, li.oldnodeid, &src, &sexp, NULL);
        if (e || !src) { free(src); FAIL(e ? e : LX_EPERM); }
        child = join(path, (const char *)arg + sizeof(li), (size_t)nl);
        if (!child) { free(src); FAIL(LX_ENOMEM); }
        if (link(src, child) != 0 || do_lstat(child, &m) != 0) { e = errno; free(src); free(child); FAIL(macfs_linux_errno(e)); }
        free(src);
        r = reply_entry(s, rsp, cap, ih->unique, child, &m, exp, 0);
        free(child);
        goto out;
    }
    case FUSE_RENAME: case FUSE_RENAME2: {
        size_t skip = ih->opcode == FUSE_RENAME ? sizeof(struct fuse_rename_in) : sizeof(struct fuse_rename2_in);
        uint64_t newdir;
        uint32_t flags = 0;
        long n1, n2;
        const char *a, *b;
        char *ndpath = NULL, *src, *dst;
        int nexp;
        if (alen < skip) FAIL(LX_EINVAL);
        memcpy(&newdir, arg, 8);
        if (ih->opcode == FUSE_RENAME2) memcpy(&flags, arg + 8, 4);
        a = (const char *)arg + skip;
        n1 = cstr_len(arg + skip, alen - skip);
        if (n1 < 0) FAIL(LX_EINVAL);
        b = a + n1 + 1;
        n2 = skip + (size_t)n1 + 1 < alen ? cstr_len((const uint8_t *)b, alen - skip - (size_t)n1 - 1) : -1;
        if (n2 < 0 || !valid_name(a, (size_t)n1) || !valid_name(b, (size_t)n2)) FAIL(LX_EINVAL);
        if (flags & ~(RENAME_NOREPLACE_LX | RENAME_EXCHANGE_LX)) FAIL(LX_EINVAL);
        NODE();
        e = node_get(s, newdir, &ndpath, &nexp, NULL);
        if (e) FAIL(e);
        if (!path || !ndpath) { free(ndpath); FAIL(LX_EACCES); }
        if (RO() || s->ex[nexp].read_only) { free(ndpath); FAIL(LX_EROFS); }
        src = join(path, a, (size_t)n1);
        dst = join(ndpath, b, (size_t)n2);
        free(ndpath);
        if (!src || !dst) { free(src); free(dst); FAIL(LX_ENOMEM); }
        {
            int rc;
#if defined(__APPLE__)
            unsigned int rf = (flags & RENAME_NOREPLACE_LX ? RENAME_EXCL : 0) | (flags & RENAME_EXCHANGE_LX ? RENAME_SWAP : 0);
            rc = rf ? renamex_np(src, dst, rf) : rename(src, dst);
#elif defined(__linux__)
            rc = flags ? renameat2(AT_FDCWD, src, AT_FDCWD, dst, (flags & RENAME_NOREPLACE_LX ? RENAME_NOREPLACE : 0) |
                                   (flags & RENAME_EXCHANGE_LX ? RENAME_EXCHANGE : 0)) : rename(src, dst);
#else
            rc = flags ? (errno = ENOSYS, -1) : rename(src, dst);
#endif
            if (rc != 0) { e = errno; free(src); free(dst); FAIL(macfs_linux_errno(e)); }
        }
        pthread_mutex_lock(&s->mu);
        if (flags & RENAME_EXCHANGE_LX) {
            /* swap: move src -> tmp marker, dst -> src, tmp -> dst */
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "\x01" "swap%llu", (unsigned long long)s->next_id++);
            move_paths(s, src, tmp, exp);
            move_paths(s, dst, src, exp);
            move_paths(s, tmp, dst, nexp);
        } else {
            move_paths(s, src, dst, nexp);
        }
        pthread_mutex_unlock(&s->mu);
        free(src); free(dst);
        r = reply_hdr(rsp, cap, ih->unique, 0, 0);
        goto out;
    }
    case FUSE_READLINK: {
        char buf[4096];
        ssize_t n;
        NODE();
        if (!path) FAIL(LX_EINVAL);
        n = readlink(path, buf, sizeof(buf));
        if (n < 0) FAIL(macfs_linux_errno(errno));
        r = reply_data(rsp, cap, ih->unique, buf, (size_t)n);
        goto out;
    }
    case FUSE_READ: {
        struct fuse_read_in in;
        struct mhandle *h;
        size_t want, got = 0;
        if (alen < sizeof(in)) FAIL(LX_EINVAL);
        memcpy(&in, arg, sizeof(in));
        h = h_get(s, in.fh);
        if (!h || h->fd < 0 || h->is_dir) { if (h) h_put(s, h); FAIL(LX_EBADF); }
        want = in.size < cap - OH ? in.size : cap - OH;
        while (got < want) {
            ssize_t n = pread(h->fd, rsp + OH + got, want - got, (off_t)(in.offset + got));
            if (n < 0) { if (errno == EINTR) continue; e = errno; h_put(s, h); FAIL(macfs_linux_errno(e)); }
            if (n == 0) break;
            got += (size_t)n;
        }
        h_put(s, h);
        pthread_mutex_lock(&s->mu);
        s->st.bytes_read += got;
        pthread_mutex_unlock(&s->mu);
        r = reply_hdr(rsp, cap, ih->unique, 0, got);
        goto out;
    }
    case FUSE_WRITE: {
        struct fuse_write_in in;
        struct fuse_write_out wo;
        struct mhandle *h;
        size_t put = 0;
        if (alen < sizeof(in)) FAIL(LX_EINVAL);
        memcpy(&in, arg, sizeof(in));
        if (alen - sizeof(in) < in.size) FAIL(LX_EINVAL);
        h = h_get(s, in.fh);
        if (!h || h->fd < 0 || h->is_dir) { if (h) h_put(s, h); FAIL(LX_EBADF); }
        if (h->exp >= 0 && s->ex[h->exp].read_only) { h_put(s, h); FAIL(LX_EROFS); }
        while (put < in.size) {
            ssize_t n = pwrite(h->fd, arg + sizeof(in) + put, in.size - put, (off_t)(in.offset + put));
            if (n < 0) { if (errno == EINTR) continue; e = errno; h_put(s, h); FAIL(macfs_linux_errno(e)); }
            if (n == 0) break;
            put += (size_t)n;
        }
        h_put(s, h);
        pthread_mutex_lock(&s->mu);
        s->st.bytes_written += put;
        pthread_mutex_unlock(&s->mu);
        wo.size = (uint32_t)put;
        wo.padding = 0;
        r = reply_data(rsp, cap, ih->unique, &wo, sizeof(wo));
        goto out;
    }
    case FUSE_FLUSH: r = reply_hdr(rsp, cap, ih->unique, 0, 0); goto out;
    case FUSE_FSYNC: case FUSE_FSYNCDIR: {
        uint64_t fh;
        struct mhandle *h;
        if (alen < 8) FAIL(LX_EINVAL);
        memcpy(&fh, arg, 8);
        h = h_get(s, fh);
        if (!h) FAIL(LX_EBADF);
        e = (h->fd >= 0 && fsync(h->fd) != 0) ? errno : 0;
        h_put(s, h);
        if (e) FAIL(macfs_linux_errno(e));
        r = reply_hdr(rsp, cap, ih->unique, 0, 0);
        goto out;
    }
    case FUSE_RELEASE: case FUSE_RELEASEDIR: {
        uint64_t fh;
        if (alen < 8) FAIL(LX_EINVAL);
        memcpy(&fh, arg, 8);
        h_release(s, fh);
        r = reply_hdr(rsp, cap, ih->unique, 0, 0);
        goto out;
    }
    case FUSE_READDIR: r = do_readdir(s, ih, arg, alen, rsp, cap, 0); goto out;
    case FUSE_READDIRPLUS: r = do_readdir(s, ih, arg, alen, rsp, cap, 1); goto out;
    case WSMFS_REV_OP_READDIRX: r = do_readdir(s, ih, arg, alen, rsp, cap, 2); goto out;
    case FUSE_STATFS: {
        struct statvfs sv;
        struct fuse_kstatfs k;
        const char *p;
        NODE();
        p = path ? path : (s->nex ? s->ex[0].path : "/");
        if (statvfs(p, &sv) != 0) FAIL(macfs_linux_errno(errno));
        memset(&k, 0, sizeof(k));
        k.blocks = (uint64_t)sv.f_blocks;
        k.bfree = (uint64_t)sv.f_bfree;
        k.bavail = (uint64_t)sv.f_bavail;
        k.files = (uint64_t)sv.f_files;
        k.ffree = (uint64_t)sv.f_ffree;
        k.bsize = (uint32_t)sv.f_bsize;
        k.frsize = (uint32_t)(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
        k.namelen = 255;
        r = reply_data(rsp, cap, ih->unique, &k, sizeof(k));
        goto out;
    }
    case FUSE_ACCESS: r = reply_hdr(rsp, cap, ih->unique, 0, 0); goto out;
    case FUSE_GETXATTR: case FUSE_LISTXATTR: case FUSE_SETXATTR: case FUSE_REMOVEXATTR:
        FAIL(LX_ENOSYS);   /* off by default (docs/mac-in-windows.md, "xattrs"): Windows shows no Mac metadata */
    default:
        FAIL(LX_ENOSYS);
    }
out:
    free(path);
    return r;
#undef FAIL
#undef NODE
#undef RO
}

size_t macfs_server_handle(struct macfs_server *s, const uint8_t *req, size_t len, uint8_t *rsp, size_t cap)
{
    struct fuse_in_header ih;
    size_t alen;
    if (!s || !req || !rsp || cap < OH || len < sizeof(ih)) return 0;
    memcpy(&ih, req, sizeof(ih));
    if (ih.len < sizeof(ih) || ih.len > len) return reply_hdr(rsp, cap, ih.unique, LX_EINVAL, 0);
    alen = ih.len - sizeof(ih);
    pthread_mutex_lock(&s->mu);
    s->st.requests++;
    pthread_mutex_unlock(&s->mu);
    return handle_req(s, &ih, req + sizeof(ih), alen, rsp, cap);
}

/* ---- lifecycle --------------------------------------------------------------------------------------------------- */
int macfs_server_create(const struct macfs_export *ex, int n, const struct macfs_server_opts *o, struct macfs_server **out)
{
    struct macfs_server *s;
    int i;
    *out = NULL;
    if (n < 0 || n > MACFS_MAX_EXPORTS) return EINVAL;
    s = calloc(1, sizeof(*s));
    if (!s) return ENOMEM;
    pthread_mutex_init(&s->mu, NULL);
    for (i = 0; i < n; i++) {
        size_t nl = strnlen(ex[i].name, sizeof(ex[i].name));
        if (!valid_name(ex[i].name, nl) || nl >= sizeof(ex[i].name) || ex[i].path[0] != '/') continue;
        if (export_by_name(s, ex[i].name, nl) >= 0) continue;
        s->ex[s->nex] = ex[i];
        s->ex[s->nex].path[sizeof(s->ex[s->nex].path) - 1] = 0;
        s->nex++;
    }
    if (o) s->o = *o;
    if (s->o.attr_timeout_s <= 0) s->o.attr_timeout_s = 1.0;
    s->next_id = 2;
    if (tab_grow(s) != 0) { free(s); return ENOMEM; }
    *out = s;
    return 0;
}

void macfs_server_destroy(struct macfs_server *s)
{
    size_t i;
    if (!s) return;
    for (i = 0; i < s->cap; i++) {
        struct mnode *n = s->ib[i];
        while (n) { struct mnode *nx = n->inext; free(n->path); free(n); n = nx; }
    }
    for (i = 0; i < s->hcap; i++) {
        if (s->h[i]->used) { s->h[i]->refs = 0; h_destroy_locked(s, s->h[i]); }
        pthread_mutex_destroy(&s->h[i]->mu);
        free(s->h[i]);
    }
    free(s->h);
    free(s->ib); free(s->pb);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

void macfs_server_stats(struct macfs_server *s, struct macfs_stats *out)
{
    pthread_mutex_lock(&s->mu);
    *out = s->st;
    out->nodes = s->n;
    pthread_mutex_unlock(&s->mu);
}

int macfs_server_export_count(struct macfs_server *s) { return s ? s->nex : 0; }

int macfs_server_client_path(struct macfs_server *s, int idx, const char *abs, char *out, size_t cap)
{
    const char *root, *rest;
    size_t rl, nl, tl;
    if (!s || idx < 0 || idx >= s->nex || !abs || abs[0] != '/') return -1;
    root = s->ex[idx].path;
    rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') rl--;
    if (rl == 1) rest = abs + 1;                               /* export "/" */
    else {
        if (strncmp(abs, root, rl) != 0 || (abs[rl] != 0 && abs[rl] != '/')) return -1;
        rest = abs[rl] == '/' ? abs + rl + 1 : abs + rl;
    }
    nl = strlen(s->ex[idx].name);
    tl = strlen(rest);
    while (tl > 0 && rest[tl - 1] == '/') tl--;
    if (nl + (tl ? 1 + tl : 0) + 1 > cap) return -1;
    memcpy(out, s->ex[idx].name, nl);
    if (tl) { out[nl] = '/'; memcpy(out + nl + 1, rest, tl); nl += 1 + tl; }
    out[nl] = 0;
    return (int)nl;
}

/* ---- configuration ----------------------------------------------------------------------------------------------- */
int macfs_parse_config(const char *text, const char *home, struct macfs_export *out, int max, char *user, size_t ucap,
                       char *err, size_t ecap)
{
    int n = 0, want_home = 1, want_disk = 0, ro_all = 0, i, folders = 0;
    const char *p = text ? text : "";
    struct macfs_export tmp[MACFS_MAX_EXPORTS];
    if (user && ucap) user[0] = 0;
    if (err && ecap) err[0] = 0;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t ll = eol ? (size_t)(eol - p) : strlen(p);
        char line[1200];
        char *eq, *k, *v;
        if (ll >= sizeof(line)) { if (err) snprintf(err, ecap, "a line is too long"); return -1; }
        memcpy(line, p, ll);
        line[ll] = 0;
        p = eol ? eol + 1 : p + ll;
        while (ll && (line[ll - 1] == '\r' || line[ll - 1] == ' ')) line[--ll] = 0;
        k = line;
        while (*k == ' ') k++;
        if (!*k || *k == '#') continue;
        eq = strchr(k, '=');
        if (!eq) { if (err) snprintf(err, ecap, "a line has no '=': %.60s", k); return -1; }
        *eq = 0;
        v = eq + 1;
        if (strcmp(k, "home") == 0) want_home = strcmp(v, "0") != 0;
        else if (strcmp(k, "disk") == 0) want_disk = strcmp(v, "1") == 0;
        else if (strcmp(k, "read_only") == 0) ro_all = strcmp(v, "1") == 0;
        else if (strcmp(k, "user") == 0) { if (user && ucap) snprintf(user, ucap, "%s", v); }
        else if (strcmp(k, "folder") == 0) {
            char *a = strchr(v, '|'), *b = a ? strrchr(v, '|') : NULL;
            if (!a || b == a || a == v) { if (err) snprintf(err, ecap, "folder needs Name|/path|rw or ro"); return -1; }
            *a = 0; *b = 0;
            if (folders >= MACFS_MAX_EXPORTS - 2) { if (err) snprintf(err, ecap, "too many folders"); return -1; }
            if (!valid_name(v, strlen(v)) || strlen(v) >= MACFS_EXPORT_NAME_MAX) { if (err) snprintf(err, ecap, "bad folder name: %.60s", v); return -1; }
            if (a[1] != '/' || strlen(a + 1) >= sizeof(tmp[0].path)) { if (err) snprintf(err, ecap, "folder path must be absolute: %.60s", a + 1); return -1; }
            if (strcmp(b + 1, "rw") != 0 && strcmp(b + 1, "ro") != 0) { if (err) snprintf(err, ecap, "folder access must be rw or ro"); return -1; }
            memset(&tmp[folders], 0, sizeof(tmp[folders]));
            snprintf(tmp[folders].name, sizeof(tmp[folders].name), "%s", v);
            snprintf(tmp[folders].path, sizeof(tmp[folders].path), "%s", a + 1);
            tmp[folders].read_only = strcmp(b + 1, "ro") == 0;
            folders++;
        }
        else if (strcmp(k, "letter") == 0 || strcmp(k, "mount") == 0 || strcmp(k, "hide_mac_files") == 0 || strcmp(k, "enabled") == 0) {
            /* Windows-side settings, ignored here */
        }
        else { if (err) snprintf(err, ecap, "unknown setting: %.40s", k); return -1; }
    }
    if (want_home && home && home[0] == '/' && n < max) {
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "Home");
        snprintf(out[n].path, sizeof(out[n].path), "%s", home);
        out[n].read_only = ro_all;
        n++;
    }
    if (want_disk && n < max) {
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "Macintosh HD");
        snprintf(out[n].path, sizeof(out[n].path), "/");
        out[n].read_only = ro_all;
        n++;
    }
    for (i = 0; i < folders && n < max; i++) {
        int k2, dup = 0;
        for (k2 = 0; k2 < n; k2++) if (strcmp(out[k2].name, tmp[i].name) == 0) dup = 1;
        if (dup) { if (err) snprintf(err, ecap, "two folders are called %.60s", tmp[i].name); return -1; }
        out[n] = tmp[i];
        if (ro_all) out[n].read_only = 1;
        n++;
    }
    return n;
}
