/*
 * wsmfs_fake.c - SELF-TEST ONLY (compiled when WSMFS_SELFTEST=1): an in-memory "host" that answers FUSE requests
 * through a fake channel, so the whole VFS client (INIT, lookup, readdirplus, read, forget accounting) can be
 * exercised on a VM that has no wsm-fs-pci device. Mount it with `mount_wsmfs -o fake none <dir>`.
 *
 * The fake channel has 8 slots in plain kernel memory with the exact wsm_fs_proto.h layout; "kick" serves every
 * SUBMITTED slot synchronously in the caller's thread (SUBMITTED -> BUSY -> DONE, same ordering as the real host).
 *
 * Tree (inode numbers = FUSE nodeids):
 *   1 /                       dir
 *   2 /hello.txt              "hello from the wsmfs fake host\n"
 *   3 /big.bin                64 MiB, byte(o) = pattern(3, o)
 *   4 /dir3000/               3000 files f00000..f02999 = nodeids 100..3099, size 1 + (i*37) % 5000, pattern(ino, o)
 *   5 /sub/  6 /sub/a/  7 /sub/a/b/  8 /sub/a/b/c.txt (pattern, 10000 bytes)
 * pattern(ino, o) = (uint8_t)(o ^ (o >> 8) ^ (o >> 16) ^ ino)
 * Semantics mirror src/wsm-virtiofs/src/fuse_server.cpp (minor capped at 31, READDIRPLUS without "."/"..",
 * every LOOKUP/READDIRPLUS entry counts one lookup), and the fake tracks outstanding lookups and open handles so
 * the self-test can prove FORGET/RELEASE accounting is exact after unmount.
 */
#include "wsmfs_kern.h"

#if WSMFS_SELFTEST

#define FAKE_NSLOTS     8u
#define FAKE_NFILES     3000u
#define FAKE_FIRST_FILE 100u
#define FAKE_MAX_INO    (FAKE_FIRST_FILE + FAKE_NFILES)
#define FAKE_BIG_SIZE   (64ULL << 20)

static const char fake_hello[] = "hello from the wsmfs fake host\n";

struct fake_ctx {
	uint8_t *base[FAKE_NSLOTS];
};

static lck_mtx_t          *g_fake_mtx = NULL;     /* serializes the fake host (like FuseServer's mutex) */
static struct wsmfs_chan  *g_fake_chan = NULL;
static uint32_t            g_lookups[FAKE_MAX_INO];
static int64_t             g_open_handles = 0;
static uint64_t            g_next_fh = 1;
static int                 g_fake_init_done = 0;

static int
fake_ensure_mtx(void)
{
	/* Called from kext start context via wsmfs_chan_get_fake (first mount); racing first mounts are serialized by
	 * the atomic compare-exchange below. */
	lck_mtx_t *m;

	if (__atomic_load_n(&g_fake_mtx, __ATOMIC_ACQUIRE) != NULL) {
		return 0;
	}
	m = lck_mtx_alloc_init(wsmfs_lck_grp, LCK_ATTR_NULL);
	if (m == NULL) {
		return ENOMEM;
	}
	lck_mtx_t *expected = NULL;
	if (!__atomic_compare_exchange_n(&g_fake_mtx, &expected, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		lck_mtx_free(m, wsmfs_lck_grp);
	}
	return 0;
}

static inline uint8_t
pattern(uint64_t ino, uint64_t o)
{
	return (uint8_t)(o ^ (o >> 8) ^ (o >> 16) ^ ino);
}

/* --- tree ----------------------------------------------------------------------------------------------------- */

static int
fake_valid(uint64_t ino)
{
	return (ino >= 1 && ino <= 8) || (ino >= FAKE_FIRST_FILE && ino < FAKE_MAX_INO);
}

static int
fake_isdir(uint64_t ino)
{
	return ino == 1 || ino == 4 || ino == 5 || ino == 6 || ino == 7;
}

static uint64_t
fake_size(uint64_t ino)
{
	if (ino == 2) return sizeof(fake_hello) - 1;
	if (ino == 3) return FAKE_BIG_SIZE;
	if (ino == 8) return 10000;
	if (ino >= FAKE_FIRST_FILE && ino < FAKE_MAX_INO) return 1 + ((ino - FAKE_FIRST_FILE) * 37) % 5000;
	return 4096;
}

/* name of child #idx of dir; returns child ino or 0 when idx is past the end */
static uint64_t
fake_child(uint64_t dir, uint64_t idx, char *name, size_t cap)
{
	switch (dir) {
	case 1: {
		static const char *const n[] = { "hello.txt", "big.bin", "dir3000", "sub" };
		static const uint64_t ino[] = { 2, 3, 4, 5 };
		if (idx >= 4) return 0;
		(void)strlcpy(name, n[idx], cap);
		return ino[idx];
	}
	case 4:
		if (idx >= FAKE_NFILES) return 0;
		(void)snprintf(name, cap, "f%05u", (unsigned)idx);
		return FAKE_FIRST_FILE + idx;
	case 5: if (idx) return 0; (void)strlcpy(name, "a", cap); return 6;
	case 6: if (idx) return 0; (void)strlcpy(name, "b", cap); return 7;
	case 7: if (idx) return 0; (void)strlcpy(name, "c.txt", cap); return 8;
	default: return 0;
	}
}

static uint64_t
fake_lookup_name(uint64_t dir, const char *name, size_t len)
{
	char buf[64];
	uint64_t i, ino;

	if (dir == 4) {
		/* f%05u */
		unsigned v = 0;
		if (len != 6 || name[0] != 'f') return 0;
		for (i = 1; i < 6; i++) {
			if (name[i] < '0' || name[i] > '9') return 0;
			v = v * 10 + (unsigned)(name[i] - '0');
		}
		return v < FAKE_NFILES ? FAKE_FIRST_FILE + v : 0;
	}
	for (i = 0; (ino = fake_child(dir, i, buf, sizeof(buf))) != 0; i++) {
		if (strlen(buf) == len && memcmp(buf, name, len) == 0) return ino;
	}
	return 0;
}

static void
fake_attr(uint64_t ino, struct fuse_attr *a)
{
	bzero(a, sizeof(*a));
	a->ino = ino;
	a->size = fake_size(ino);
	a->blocks = (a->size + 511) / 512;
	a->atime = a->mtime = a->ctime = 1765238400ULL;   /* 2025-12-09 */
	a->mode = fake_isdir(ino) ? (FUSE_S_IFDIR | 0755) : (FUSE_S_IFREG | 0644);
	a->nlink = fake_isdir(ino) ? 2 : 1;
	a->blksize = 4096;
}

static void
fake_entry(uint64_t ino, struct fuse_entry_out *e)
{
	bzero(e, sizeof(*e));
	e->nodeid = ino;
	e->entry_valid = 1;
	e->attr_valid = 1;
	fake_attr(ino, &e->attr);
	g_lookups[ino]++;
}

/* --- request handler ----------------------------------------------------------------------------------------- */

static size_t
reply(uint8_t *rsp, size_t cap, uint64_t unique, int linux_err, const void *data, size_t n)
{
	struct fuse_out_header h;
	size_t total = sizeof(h) + (linux_err ? 0 : n);

	if (total > cap) {
		linux_err = 5; /* EIO */
		total = sizeof(h);
	}
	h.len = (uint32_t)total;
	h.error = linux_err ? -linux_err : 0;
	h.unique = unique;
	memcpy(rsp, &h, sizeof(h));
	if (!linux_err && n) {
		memcpy(rsp + sizeof(h), data, n);
	}
	return total;
}

/* payload already written at rsp + sizeof(header) */
static size_t
reply_inplace(uint8_t *rsp, uint64_t unique, size_t n)
{
	struct fuse_out_header h;

	h.len = (uint32_t)(sizeof(h) + n);
	h.error = 0;
	h.unique = unique;
	memcpy(rsp, &h, sizeof(h));
	return sizeof(h) + n;
}

size_t
wsmfs_fake_handle(const uint8_t *req, size_t req_len, uint8_t *rsp, size_t rsp_cap)
{
	struct fuse_in_header h;
	const uint8_t *arg;
	size_t alen;
	uint8_t *out = rsp + sizeof(struct fuse_out_header);
	size_t out_cap = rsp_cap - sizeof(struct fuse_out_header);

	if (req_len < sizeof(h) || rsp_cap < sizeof(struct fuse_out_header)) {
		return 0;
	}
	memcpy(&h, req, sizeof(h));
	arg = req + sizeof(h);
	alen = (h.len && h.len <= req_len ? h.len : req_len) - sizeof(h);

	switch (h.opcode) {
	case FUSE_INIT: {
		struct fuse_init_in in;
		struct fuse_init_out o;
		if (alen < sizeof(in)) return reply(rsp, rsp_cap, h.unique, 22, NULL, 0);
		memcpy(&in, arg, sizeof(in));
		bzero(&o, sizeof(o));
		o.major = 7;
		o.minor = in.minor < 31 ? in.minor : 31;
		o.max_readahead = in.max_readahead;
		o.flags = in.flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_DO_READDIRPLUS | FUSE_READDIRPLUS_AUTO);
		o.max_background = 64;
		o.congestion_threshold = 48;
		o.max_write = 1u << 20;
		o.time_gran = 100;
		o.max_pages = 256;
		g_fake_init_done = 1;
		return reply(rsp, rsp_cap, h.unique, 0, &o, sizeof(o));
	}
	case FUSE_DESTROY:
		return reply(rsp, rsp_cap, h.unique, 0, NULL, 0);
	case FUSE_FORGET: {
		struct fuse_forget_in f;
		if (alen >= sizeof(f) && fake_valid(h.nodeid) && h.nodeid != 1) {
			memcpy(&f, arg, sizeof(f));
			g_lookups[h.nodeid] = g_lookups[h.nodeid] > f.nlookup ? g_lookups[h.nodeid] - (uint32_t)f.nlookup : 0;
		}
		return 0;
	}
	case FUSE_BATCH_FORGET: {
		struct fuse_batch_forget_in b;
		uint32_t i;
		if (alen < sizeof(b)) return 0;
		memcpy(&b, arg, sizeof(b));
		for (i = 0; i < b.count && alen >= sizeof(b) + (i + 1) * sizeof(struct fuse_forget_one); i++) {
			struct fuse_forget_one o;
			memcpy(&o, arg + sizeof(b) + i * sizeof(o), sizeof(o));
			if (fake_valid(o.nodeid) && o.nodeid != 1) {
				if (g_lookups[o.nodeid] < o.nlookup) {
					WSMFS_LOG("fake: FORGET of %llu x%llu but only %u lookups outstanding (client bug)",
					    (unsigned long long)o.nodeid, (unsigned long long)o.nlookup, g_lookups[o.nodeid]);
					g_lookups[o.nodeid] = 0;
				} else {
					g_lookups[o.nodeid] -= (uint32_t)o.nlookup;
				}
			}
		}
		return 0;
	}
	case FUSE_LOOKUP: {
		struct fuse_entry_out e;
		size_t n = strnlen((const char *)arg, alen);
		uint64_t ino;
		if (!fake_valid(h.nodeid) || !fake_isdir(h.nodeid)) return reply(rsp, rsp_cap, h.unique, 2, NULL, 0);
		if (n == alen) return reply(rsp, rsp_cap, h.unique, 22, NULL, 0);   /* no NUL */
		ino = fake_lookup_name(h.nodeid, (const char *)arg, n);
		if (ino == 0) return reply(rsp, rsp_cap, h.unique, 2, NULL, 0);
		fake_entry(ino, &e);
		return reply(rsp, rsp_cap, h.unique, 0, &e, sizeof(e));
	}
	case FUSE_GETATTR: {
		struct fuse_attr_out o;
		if (!fake_valid(h.nodeid)) return reply(rsp, rsp_cap, h.unique, 2, NULL, 0);
		bzero(&o, sizeof(o));
		o.attr_valid = 1;
		fake_attr(h.nodeid, &o.attr);
		return reply(rsp, rsp_cap, h.unique, 0, &o, sizeof(o));
	}
	case FUSE_OPEN:
	case FUSE_OPENDIR: {
		struct fuse_open_in in;
		struct fuse_open_out o;
		if (alen < sizeof(in) || !fake_valid(h.nodeid)) return reply(rsp, rsp_cap, h.unique, 22, NULL, 0);
		memcpy(&in, arg, sizeof(in));
		if ((h.opcode == FUSE_OPENDIR) != (fake_isdir(h.nodeid) != 0)) {
			return reply(rsp, rsp_cap, h.unique, h.opcode == FUSE_OPENDIR ? 20 : 21, NULL, 0);
		}
		if (in.flags & 3) return reply(rsp, rsp_cap, h.unique, 30, NULL, 0);   /* EROFS */
		bzero(&o, sizeof(o));
		o.fh = g_next_fh++;
		g_open_handles++;
		return reply(rsp, rsp_cap, h.unique, 0, &o, sizeof(o));
	}
	case FUSE_RELEASE:
	case FUSE_RELEASEDIR:
		g_open_handles--;
		return reply(rsp, rsp_cap, h.unique, 0, NULL, 0);
	case FUSE_FLUSH:
	case FUSE_FSYNC:
	case FUSE_ACCESS:
		return reply(rsp, rsp_cap, h.unique, 0, NULL, 0);
	case FUSE_READ: {
		struct fuse_read_in in;
		uint64_t sz, i, n;
		if (alen < sizeof(in) || !fake_valid(h.nodeid) || fake_isdir(h.nodeid)) {
			return reply(rsp, rsp_cap, h.unique, 22, NULL, 0);
		}
		memcpy(&in, arg, sizeof(in));
		if (in.fh == 0) return reply(rsp, rsp_cap, h.unique, 9, NULL, 0);
		sz = fake_size(h.nodeid);
		n = in.offset >= sz ? 0 : sz - in.offset;
		if (n > in.size) n = in.size;
		if (n > (1u << 20)) n = 1u << 20;
		if (n > out_cap) n = out_cap;
		for (i = 0; i < n; i++) {
			out[i] = h.nodeid == 2 ? (uint8_t)fake_hello[in.offset + i] : pattern(h.nodeid, in.offset + i);
		}
		return reply_inplace(rsp, h.unique, (size_t)n);
	}
	case FUSE_READDIR:
	case FUSE_READDIRPLUS: {
		struct fuse_read_in in;
		int plus = h.opcode == FUSE_READDIRPLUS;
		size_t used = 0;
		uint64_t idx;
		char name[64];
		if (alen < sizeof(in) || !fake_valid(h.nodeid) || !fake_isdir(h.nodeid)) {
			return reply(rsp, rsp_cap, h.unique, 22, NULL, 0);
		}
		memcpy(&in, arg, sizeof(in));
		for (idx = in.offset;; idx++) {
			uint64_t ino = fake_child(h.nodeid, idx, name, sizeof(name));
			size_t nl, rec, total;
			struct fuse_dirent d;
			if (ino == 0) break;
			nl = strlen(name);
			rec = FUSE_DIRENT_ALIGN(sizeof(d) + nl);
			total = rec + (plus ? sizeof(struct fuse_entry_out) : 0);
			if (used + total > in.size || used + total > out_cap) break;
			bzero(out + used, total);
			if (plus) {
				struct fuse_entry_out e;
				fake_entry(ino, &e);
				memcpy(out + used, &e, sizeof(e));
				used += sizeof(e);
			}
			d.ino = ino;
			d.off = idx + 1;
			d.namelen = (uint32_t)nl;
			d.type = fake_isdir(ino) ? 4 : 8;
			memcpy(out + used, &d, sizeof(d));
			memcpy(out + used + sizeof(d), name, nl);
			used += rec;
		}
		return reply_inplace(rsp, h.unique, used);
	}
	case FUSE_STATFS: {
		struct fuse_kstatfs k;
		bzero(&k, sizeof(k));
		k.blocks = 1u << 20; k.bfree = 1u << 19; k.bavail = 1u << 19; k.files = 1u << 16; k.ffree = 1u << 15;
		k.bsize = k.frsize = 4096; k.namelen = 255;
		return reply(rsp, rsp_cap, h.unique, 0, &k, sizeof(k));
	}
	case FUSE_INTERRUPT:
		return 0;
	default:
		return reply(rsp, rsp_cap, h.unique, 38, NULL, 0);   /* ENOSYS */
	}
}

/* --- fake channel -------------------------------------------------------------------------------------------- */

static void
fake_kick(void *vctx)
{
	struct fake_ctx *c = (struct fake_ctx *)vctx;
	uint32_t i;

	lck_mtx_lock(g_fake_mtx);
	for (i = 0; i < FAKE_NSLOTS; i++) {
		struct wsmfs_slot_hdr *hdr = (struct wsmfs_slot_hdr *)c->base[i];
		uint32_t expect = WSMFS_SLOT_SUBMITTED;
		size_t n, cap;
		if (!__atomic_compare_exchange_n(&hdr->state, &expect, WSMFS_SLOT_BUSY, 0, __ATOMIC_ACQ_REL,
		    __ATOMIC_ACQUIRE)) {
			continue;
		}
		cap = hdr->rsp_cap < WSMFS_RSP_MAX ? hdr->rsp_cap : WSMFS_RSP_MAX;
		n = wsmfs_fake_handle(c->base[i] + WSMFS_REQ_OFF, hdr->req_len < WSMFS_REQ_MAX ? hdr->req_len : WSMFS_REQ_MAX,
		    c->base[i] + WSMFS_RSP_OFF, cap);
		hdr->rsp_len = (uint32_t)n;
		__atomic_store_n(&hdr->state, WSMFS_SLOT_DONE, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(g_fake_mtx);
}

static uint64_t
fake_epoch(void *ctx)
{
	(void)ctx;
	return 1;
}

static void
fake_destroy(void *vctx)
{
	struct fake_ctx *c = (struct fake_ctx *)vctx;
	uint32_t i;

	for (i = 0; i < FAKE_NSLOTS; i++) {
		wsmfs_free(c->base[i], WSMFS_SLOT_SIZE);
	}
	wsmfs_free(c, sizeof(*c));
}

int
wsmfs_chan_get_fake(struct wsmfs_chan **out)
{
	static const struct wsmfs_chan_ops ops = {
		.kick = fake_kick, .read_epoch = fake_epoch, .set_host_poll = NULL, .destroy = fake_destroy,
	};
	struct fake_ctx *c;
	struct wsmfs_chan *ch;
	uint32_t i;
	int err;

	*out = NULL;
	err = fake_ensure_mtx();
	if (err) {
		return err;
	}
	lck_mtx_lock(g_fake_mtx);
	if (g_fake_chan != NULL) {
		ch = g_fake_chan;
		wsmfs_chan_ref(ch);        /* under g_fake_mtx, so fini cannot drop the last reference meanwhile */
		lck_mtx_unlock(g_fake_mtx);
		*out = ch;
		return 0;
	}
	lck_mtx_unlock(g_fake_mtx);

	c = (struct fake_ctx *)wsmfs_zalloc(sizeof(*c));
	if (c == NULL) {
		return ENOMEM;
	}
	for (i = 0; i < FAKE_NSLOTS; i++) {
		c->base[i] = (uint8_t *)wsmfs_zalloc(WSMFS_SLOT_SIZE);
		if (c->base[i] == NULL) {
			fake_destroy(c);
			return ENOMEM;
		}
	}
	err = wsmfs_chan_create(FAKE_NSLOTS, c->base, &ops, c, "fake", &ch);
	if (err) {
		fake_destroy(c);
		return err;
	}
	lck_mtx_lock(g_fake_mtx);
	if (g_fake_chan == NULL) {
		g_fake_chan = ch;          /* the global keeps the creation reference */
		wsmfs_chan_ref(ch);        /* ... and the caller gets its own */
		lck_mtx_unlock(g_fake_mtx);
	} else {
		lck_mtx_unlock(g_fake_mtx);
		wsmfs_chan_unref(ch);      /* lost a race */
		return wsmfs_chan_get_fake(out);
	}
	*out = ch;
	WSMFS_LOG("fake channel created (%u slots, self-test build)", FAKE_NSLOTS);
	return 0;
}

uint64_t
wsmfs_fake_outstanding_lookups(void)
{
	uint64_t sum = 0;
	uint32_t i;
	if (g_fake_mtx == NULL) return 0;
	lck_mtx_lock(g_fake_mtx);
	for (i = 2; i < FAKE_MAX_INO; i++) sum += g_lookups[i];
	if (g_open_handles != 0) {
		WSMFS_LOG("fake: %lld file handles still open", (long long)g_open_handles);
	}
	lck_mtx_unlock(g_fake_mtx);
	return sum;
}

void
wsmfs_fake_fini(void)
{
	struct wsmfs_chan *ch;

	if (g_fake_mtx == NULL) {
		return;
	}
	lck_mtx_lock(g_fake_mtx);
	ch = g_fake_chan;
	g_fake_chan = NULL;
	lck_mtx_unlock(g_fake_mtx);
	if (ch != NULL) {
		wsmfs_chan_kill(ch);
		wsmfs_chan_unref(ch);
	}
	lck_mtx_free(g_fake_mtx, wsmfs_lck_grp);
	g_fake_mtx = NULL;
	(void)g_fake_init_done;
}

#endif /* WSMFS_SELFTEST */
