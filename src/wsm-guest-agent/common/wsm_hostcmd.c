#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE              // flock() on glibc; always available on macOS
#define _DARWIN_C_SOURCE
#include "wsm_hostcmd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int wsm_hostcmd_path(char *out, size_t outlen) {
    const char *o = getenv("WSM_HOST_COMMANDS");
    int k;
    if (o && *o) k = snprintf(out, outlen, "%s", o);
    else {
        const char *h = getenv("HOME");
        if (!h || !*h) return -1;
        k = snprintf(out, outlen, "%s/Library/Caches/WSM/host-commands", h);
    }
    return (k < 0 || (size_t)k >= outlen) ? -1 : 0;
}

// skip: the bytes at off continue a line that was dropped as too long; ignore up to its newline.
typedef struct { unsigned long long dev, ino, off, skip; } pos;

#define STALE_SECONDS 120            // first run: commands older than this are not replayed

#define READ_CAP (1u << 20)          // at most 1 MiB per poll; the rest on the next one

// Reads complete lines of fd from p->off; advances p->off. Returns lines handled.
static int consume(int fd, off_t size, pos *p, void (*handle)(const char *, void *), void *ctx) {
    if ((unsigned long long)size <= p->off) return 0;
    size_t want = (size_t)((unsigned long long)size - p->off);
    if (want > READ_CAP) want = READ_CAP;
    char *buf = (char *)malloc(want + 1);
    if (!buf) return 0;
    size_t got = 0;
    while (got < want) {
        ssize_t r = pread(fd, buf + got, want - got, (off_t)(p->off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    int n = 0;
    size_t start = 0;
    if (p->skip) {                   // finish dropping the over-long line
        char *nl = (char *)memchr(buf, '\n', got);
        if (!nl) {
            p->off += got;
            free(buf);
            return 0;
        }
        start = (size_t)(nl - buf) + 1;
        p->skip = 0;
    }
    for (size_t i = start; i < got; i++) {
        if (buf[i] != '\n') continue;
        size_t len = i - start;
        if (len && buf[start + len - 1] == '\r') len--;
        if (len > 0 && len <= WSM_HOSTCMD_MAX_LINE && !memchr(buf + start, 0, len)) {
            char save = buf[start + len];
            buf[start + len] = 0;
            handle(buf + start, ctx);
            buf[start + len] = save;
            n++;
        }
        start = i + 1;
    }
    // An unfinished line waits for its newline, unless it is already too long to be a command.
    if (got - start > WSM_HOSTCMD_MAX_LINE) {
        start = got;
        p->skip = 1;
    }
    p->off += start;
    free(buf);
    return n;
}

static void read_state(int sfd, pos *cur, pos *old) {
    char b[256];
    memset(cur, 0, sizeof *cur);
    memset(old, 0, sizeof *old);
    ssize_t r = pread(sfd, b, sizeof b - 1, 0);
    if (r <= 0) return;
    b[r] = 0;
    char *l = strstr(b, "cur ");
    if (l) sscanf(l, "cur %llu %llu %llu %llu", &cur->dev, &cur->ino, &cur->off, &cur->skip);
    l = strstr(b, "old ");
    if (l) sscanf(l, "old %llu %llu %llu %llu", &old->dev, &old->ino, &old->off, &old->skip);
}

static int write_state(int sfd, const pos *cur, const pos *old) {
    char b[256];
    int k = snprintf(b, sizeof b, "cur %llu %llu %llu %llu\nold %llu %llu %llu %llu\n",
                     cur->dev, cur->ino, cur->off, cur->skip, old->dev, old->ino, old->off, old->skip);
    if (ftruncate(sfd, 0) != 0 || pwrite(sfd, b, (size_t)k, 0) != k) return -1;
    return 0;
}

static int same(const struct stat *st, const pos *p) {
    return p->ino && (unsigned long long)st->st_dev == p->dev && (unsigned long long)st->st_ino == p->ino;
}

int wsm_hostcmd_poll(const char *cmd_path, const char *state_path, size_t rotate_bytes,
                     void (*handle)(const char *line, void *ctx), void *ctx) {
    int sfd = open(state_path, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (sfd < 0) return -1;
    if (flock(sfd, LOCK_EX | LOCK_NB) != 0) { close(sfd); return 0; }   // another poller: skip
    pos cur, old;
    read_state(sfd, &cur, &old);
    struct stat sst;
    int first_run = fstat(sfd, &sst) == 0 && sst.st_size == 0;   // no state written yet
    int n = 0;
    char oldpath[1200];
    snprintf(oldpath, sizeof oldpath, "%s.old", cmd_path);

    // 1. The rest of a rotated file (a line appended while it was being renamed).
    if (old.ino) {
        int fd = open(oldpath, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && same(&st, &old)) {
            if ((unsigned long long)st.st_size >= old.off) n += consume(fd, st.st_size, &old, handle, ctx);
        }
        if (fd >= 0) close(fd);
        unlink(oldpath);
        memset(&old, 0, sizeof old);
    }

    // 2. The current file.
    int fd = open(cmd_path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (!same(&st, &cur) || (unsigned long long)st.st_size < cur.off) {   // new file or truncated
            cur.dev = (unsigned long long)st.st_dev; cur.ino = (unsigned long long)st.st_ino;
            cur.off = 0;
            cur.skip = 0;
            // Caches survive a reboot: on the very first poll, an old file holds commands for a
            // session that is gone (an OPENURL from yesterday must not open now). Start at its end.
            if (first_run && time(NULL) - st.st_mtime > STALE_SECONDS) cur.off = (unsigned long long)st.st_size;
        }
        n += consume(fd, st.st_size, &cur, handle, ctx);
        // 3. Everything read and the file is big: rotate. Appends after the rename create a new file.
        if (cur.off == (unsigned long long)st.st_size && st.st_size >= (off_t)rotate_bytes &&
            rename(cmd_path, oldpath) == 0) {
            old = cur;
            memset(&cur, 0, sizeof cur);
        }
    }
    if (fd >= 0) close(fd);
    int rc = write_state(sfd, &cur, &old);
    flock(sfd, LOCK_UN);
    close(sfd);
    return rc ? -1 : n;
}
