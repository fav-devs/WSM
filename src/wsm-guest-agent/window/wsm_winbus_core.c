/*
 * wsm_winbus_core.c - see wsm_winbus_core.h.
 *
 * Why the down side never writes to the g2h ring: the host's reader thread sometimes writes a command while it reads
 * (a FULL after a lost base). If our down side could block on the g2h ring (held by the up thread, itself waiting for
 * the host to read), the host would wait for h2g room that only the down side makes: a stall until the host's write
 * timeout. So the down side only reads h2g and writes the helper's socket; a failed connect is handed to the up thread.
 */
#define _POSIX_C_SOURCE 200809L
#include "wsm_winbus_core.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int wsmwin_send(struct wsmbus_ring_view *tx, const struct wsmwin_io *io, uint16_t type, uint32_t session,
                const void *p, size_t n, uint32_t max_chunk)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t chunk_max = max_chunk && max_chunk < tx->max_payload ? max_chunk : tx->max_payload;
    int first = 1;
    while (n || first) {
        uint32_t chunk = n > chunk_max ? chunk_max : (uint32_t)n;
        int rc;
        first = 0;
        for (;;) {
            rc = wsmbus_ring_write(tx, type, 0, session, 0, chunk ? b : NULL, chunk);
            if (rc != WSMBUS_E_AGAIN) break;
            if (!wsmbus_ring_producer_prepare_wait(tx, chunk)) continue;
            if (io->notify) io->notify(io->ctx);           /* the host may be asleep with data queued */
            if (io->wait_room && io->wait_room(io->ctx)) return WSMBUS_E_AGAIN;
        }
        if (rc != 0) return rc;
        if (wsmbus_ring_take_consumer_wake(tx) && io->notify) io->notify(io->ctx);
        b += chunk;
        n -= chunk;
    }
    return 0;
}

void wsmwin_relay_init(struct wsmwin_relay *r, struct wsmbus_ring_view *rx, struct wsmbus_ring_view *tx,
                       const struct wsmwin_io *io, uint32_t max_chunk)
{
    memset(r, 0, sizeof(*r));
    r->rx = rx;
    r->tx = tx;
    r->io = *io;
    r->max_chunk = max_chunk;
    r->fd = -1;
    r->wfd = -1;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
}

void wsmwin_relay_destroy(struct wsmwin_relay *r)
{
    if (r->fd >= 0) close(r->fd);
    if (r->wfd >= 0) close(r->wfd);
    r->fd = r->wfd = -1;
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
}

void wsmwin_relay_stop(struct wsmwin_relay *r)
{
    pthread_mutex_lock(&r->mu);
    r->stop = 1;
    if (r->fd >= 0) shutdown(r->fd, SHUT_RDWR);   /* the up thread's read returns; it closes the fd */
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

void *wsmwin_relay_up(void *arg)
{
    struct wsmwin_relay *r = (struct wsmwin_relay *)arg;
    enum { BUF = 256 * 1024 };
    uint8_t *buf = (uint8_t *)malloc(BUF);
    if (!buf) return NULL;
    for (;;) {
        int fd;
        uint32_t s;
        ssize_t n;
        pthread_mutex_lock(&r->mu);
        while (!r->stop && r->fd < 0 && !r->reset_pending) pthread_cond_wait(&r->cv, &r->mu);
        if (r->stop) { pthread_mutex_unlock(&r->mu); break; }
        if (r->reset_pending) {                      /* a connect failed: tell the host its session is over */
            s = r->reset_pending;
            r->reset_pending = 0;
            pthread_mutex_unlock(&r->mu);
            if (wsmwin_send(r->tx, &r->io, WSMBUS_WIN_RESET, s, NULL, 0, r->max_chunk) == WSMBUS_E_IO) break;
            continue;
        }
        fd = r->fd;
        s = r->session;
        pthread_mutex_unlock(&r->mu);

        n = read(fd, buf, BUF);
        if (n > 0) {
            int rc = wsmwin_send(r->tx, &r->io, WSMBUS_WIN_BYTES, s, buf, (size_t)n, r->max_chunk);
            pthread_mutex_lock(&r->mu);
            r->bytes_up += (uint64_t)n;
            if (rc == WSMBUS_E_IO) r->errors++;
            pthread_mutex_unlock(&r->mu);
            if (rc == WSMBUS_E_IO) break;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        /* The helper closed (or the down side shut the socket for a newer session): this session is over. */
        pthread_mutex_lock(&r->mu);
        if (r->fd == fd) r->fd = -1;                 /* else the down side already let go of it */
        pthread_mutex_unlock(&r->mu);
        close(fd);
        if (wsmwin_send(r->tx, &r->io, WSMBUS_WIN_RESET, s, NULL, 0, r->max_chunk) == WSMBUS_E_IO) break;
    }
    free(buf);
    return NULL;
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int wsmwin_relay_down(struct wsmwin_relay *r)
{
    struct wsmbus_frame f;
    const uint8_t *p;
    int rc, handled = 0;
    while ((rc = wsmbus_ring_peek(r->rx, &f, &p)) == 1) {
        int wfd = -1;
        pthread_mutex_lock(&r->mu);
        if (f.type == WSMBUS_WIN_RESET) {
            /* New host session: let go of the old connection (the up thread closes its fd and reports the old session
               as ended, which the host ignores as stale). Connect lazily on the first bytes: while the host still
               uses an ssh tunnel, holding the helper's single connection slot would starve it. */
            if (r->fd >= 0) shutdown(r->fd, SHUT_RDWR);
            r->fd = -1;
            if (r->wfd >= 0) close(r->wfd);
            r->wfd = -1;
            r->session = f.aux;
            r->failed = 0;
            r->sessions++;
        } else if (f.type == WSMBUS_WIN_BYTES && f.aux == r->session && r->session && r->failed != r->session) {
            if (r->wfd < 0) {
                int fd = r->io.connect_helper ? r->io.connect_helper(r->io.ctx) : -1;
                int dfd = fd >= 0 ? dup(fd) : -1;
                if (dfd < 0) {
                    if (fd >= 0) close(fd);
                    r->connect_failures++;
                    r->failed = r->session;
                    r->reset_pending = r->session;
                } else {
                    r->connects++;
                    r->fd = fd;          /* the up thread's: it reads and closes it */
                    r->wfd = dfd;        /* ours: commands are written here, outside the lock */
                }
                pthread_cond_broadcast(&r->cv);
            }
            wfd = r->wfd;
        } else {
            r->stale++;
        }
        pthread_mutex_unlock(&r->mu);
        if (wfd >= 0) {
            /* Only this function closes wfd, so it stays valid here. shutdown() ends the socket for both fds: the up
               thread then reads EOF and reports the session as ended. */
            if (write_all(wfd, p, f.len) != 0) shutdown(wfd, SHUT_RDWR);
            else {
                pthread_mutex_lock(&r->mu);
                r->bytes_down += f.len;
                pthread_mutex_unlock(&r->mu);
            }
        }
        wsmbus_ring_consume(r->rx);
        if (wsmbus_ring_take_producer_wake(r->rx) && r->io.notify) r->io.notify(r->io.ctx);
        handled++;
    }
    return rc < 0 ? rc : handled;
}
