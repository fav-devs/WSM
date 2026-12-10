/*
 * macfs_server.h - FUSE server over the Mac's own file system (POSIX calls), the answering half of the reverse channel
 * (docs/mac-in-windows.md). Transport-free: macfs_server_handle() takes one FUSE request exactly as the Windows client
 * wrote it into a slot and writes the reply straight into the slot's reply area (READ data goes from pread() into the
 * reply, WRITE data from the request into pwrite(): no extra copy).
 *
 * Portable C (macOS and Linux; Linux builds it for the loopback tests in src/wsm-macfs/tests). Thread-safe: one mutex for
 * the node and handle tables, never held across a file-system call. Credentials are the calling thread's: the daemon sets
 * per-thread uid/gid (pthread_setugid_np) on its workers, so every check is the Mac user's.
 *
 * Namespace: node 1 is a virtual directory whose children are the exports ("Home", "Macintosh HD", chosen folders).
 */
#ifndef MACFS_SERVER_H
#define MACFS_SERVER_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACFS_EXPORT_NAME_MAX 64
#define MACFS_MAX_EXPORTS     32

struct macfs_export {
    char name[MACFS_EXPORT_NAME_MAX];   /* name under the root; no '/', not "." or ".." */
    char path[1024];                    /* absolute Mac path */
    int  read_only;
};

struct macfs_server_opts {
    double attr_timeout_s;              /* entry/attr validity sent to the client (it also has its own change feed) */
    int    allow_xattr;                 /* 0 (default): xattr requests answer ENOSYS / are refused */
    int    cross_mounts;                /* 0 (default): never enter another volume of a denied type (wsmfs, nfs, smbfs,
                                         * autofs, devfs, ...); other local volumes are entered */
    uint32_t uid, gid;                  /* the Mac user the requests act as (used for the NOWRITE hint only; the real
                                         * permission checks come from the thread's credentials) */
};

struct macfs_server;
struct macfs_stats {
    uint64_t requests, errors, bytes_read, bytes_written;
    uint64_t nodes, handles;            /* currently alive */
};

int    macfs_server_create(const struct macfs_export *exports, int n, const struct macfs_server_opts *opts,
                           struct macfs_server **out);
void   macfs_server_destroy(struct macfs_server *s);
/* Returns the reply length written to rsp (0 = no reply: FORGET, BATCH_FORGET, INTERRUPT). Never more than cap; a reply
 * that would not fit becomes an error reply (ERANGE / EIO). */
size_t macfs_server_handle(struct macfs_server *s, const uint8_t *req, size_t len, uint8_t *rsp, size_t cap);
void   macfs_server_stats(struct macfs_server *s, struct macfs_stats *out);

/* Change feed: translates an absolute Mac path into the client's namespace for export `idx` ("Home/Documents/x").
 * Returns the length written to out (no NUL counted, NUL-terminated), or -1 if the path is not inside that export or
 * does not fit. A path can be inside several exports (Home and Macintosh HD): the caller asks each. */
int    macfs_server_export_count(struct macfs_server *s);
int    macfs_server_client_path(struct macfs_server *s, int idx, const char *abs_path, char *out, size_t cap);

/* errno of this OS -> Linux errno (what FUSE carries) */
int    macfs_linux_errno(int e);

/* Parses the export configuration text written by the Windows side (docs/mac-in-windows.md):
 *   home=1|0  disk=1|0  read_only=1|0  folder=Name|/abs/path|rw|ro  user=<short name or uid>
 * `home` is the home directory of the user; `disk` is "/" as "Macintosh HD". Returns the number of exports, or -1 with
 * a message in err. user_out receives the user= value ("" if absent). */
int    macfs_parse_config(const char *text, const char *home_dir, struct macfs_export *out, int max, char *user_out,
                          size_t user_cap, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif
#endif
