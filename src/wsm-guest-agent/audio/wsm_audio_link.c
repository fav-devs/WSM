/* wsm_audio_link.c - see wsm_audio_link.h. */
#include "wsm_audio_link.h"

#include <string.h>

static uint32_t f2bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bits2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

void wsmaudio_link_attach(struct wsmaudio_link *l, const struct wsmbus_ring_view *rx, const struct wsmbus_ring_view *tx,
                          const struct wsmbus_audio_open *fmt)
{
    l->rx = *rx;
    l->tx = *tx;
    l->fmt = *fmt;
    l->cur_data = NULL;
    l->cur_off = 0;
    l->prebuffering = 1;
    l->chunk_bytes = wsmbus_frame_bytes(fmt->period_frames * fmt->channels * (uint32_t)sizeof(float));
    l->vol_sent_seq = atomic_load(&l->vol_seq) - 1u;   /* send the current volume first */
    memset(&l->stats, 0, sizeof(l->stats));
    atomic_store(&l->state, WSMAUDIO_LIVE);
}

void wsmaudio_link_quiesce(struct wsmaudio_link *l)
{
    atomic_store(&l->state, WSMAUDIO_CLOSING);
    /* seq_cst store above, seq_cst load below; the IO thread does the mirror image: one of us sees the other. */
    while (atomic_load(&l->io_busy)) {
        /* spin: an IO cycle copies a few KiB, microseconds */
    }
    atomic_store(&l->state, WSMAUDIO_DOWN);
}

int wsmaudio_io_begin(struct wsmaudio_link *l)
{
    atomic_store(&l->io_busy, 1);
    if (atomic_load(&l->state) != WSMAUDIO_LIVE) {
        atomic_store(&l->io_busy, 0);
        return 0;
    }
    return 1;
}

void wsmaudio_io_end(struct wsmaudio_link *l) { atomic_store(&l->io_busy, 0); }

void wsmaudio_set_volume(struct wsmaudio_link *l, float scalar, int muted)
{
    if (!(scalar >= 0.0f)) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    atomic_store(&l->vol_bits, f2bits(scalar));
    atomic_store(&l->vol_muted, muted ? 1u : 0u);
    atomic_fetch_add(&l->vol_seq, 1u);
}

static int send_volume(struct wsmaudio_link *l)
{
    uint32_t seq = atomic_load(&l->vol_seq);
    struct wsmbus_audio_volume v;
    int rc;
    if (seq == l->vol_sent_seq) return 0;
    v.scalar = bits2f(atomic_load(&l->vol_bits));
    v.muted = atomic_load(&l->vol_muted);
    rc = wsmbus_ring_write(&l->tx, WSMBUS_AU_VOLUME, 0, 0, 0, &v, sizeof(v));
    if (rc == 0) l->vol_sent_seq = seq;
    return rc == WSMBUS_E_AGAIN ? 0 : rc;   /* full: try again next cycle */
}

int wsmaudio_out_write(struct wsmaudio_link *l, const float *samples, uint32_t frames, uint64_t ts_ns)
{
    int rc = send_volume(l);
    if (rc < 0) return rc;
    if (!frames) return 0;
    rc = wsmbus_ring_write_or_drop(&l->tx, WSMBUS_AU_PCM, 0, frames, ts_ns, samples,
                                   frames * l->fmt.channels * (uint32_t)sizeof(float));
    if (rc == 1) l->stats.drops++;
    else if (rc == 0) l->stats.frames += frames;
    return rc;
}

static uint64_t queued_frames(const struct wsmaudio_link *l)
{
    return wsmbus_ring_queued(&l->rx) / l->chunk_bytes * l->fmt.period_frames;
}

int wsmaudio_in_read(struct wsmaudio_link *l, float *out, uint32_t frames)
{
    const uint32_t ch = l->fmt.channels;
    uint32_t done = 0, real = 0;
    if (l->prebuffering) {
        /* Start (or restart after an underrun) only with the host's target level queued, or the first cycles would
           all be partial. */
        if (queued_frames(l) < l->fmt.target_frames) {
            memset(out, 0, (size_t)frames * ch * sizeof(float));
            return 0;
        }
        l->prebuffering = 0;
    }
    while (done < frames) {
        uint32_t avail, n;
        if (!l->cur_data) {
            int rc = wsmbus_ring_peek(&l->rx, &l->cur, &l->cur_data);
            if (rc < 0) return rc;
            if (rc == 0) {
                l->cur_data = NULL;
                l->stats.underruns++;
                l->prebuffering = 1;
                break;
            }
            if (l->cur.type != WSMBUS_AU_PCM || l->cur.aux == 0 ||
                (uint64_t)l->cur.aux * ch * sizeof(float) != l->cur.len) {
                if (l->cur.type == WSMBUS_AU_PCM) l->stats.bad_frames++;
                wsmbus_ring_consume(&l->rx);   /* control frames are for the worker of the OUT link only */
                l->cur_data = NULL;
                continue;
            }
            l->cur_off = 0;
        }
        avail = l->cur.aux - l->cur_off;
        n = frames - done < avail ? frames - done : avail;
        memcpy(out + (size_t)done * ch, l->cur_data + (size_t)l->cur_off * ch * sizeof(float), (size_t)n * ch * sizeof(float));
        done += n;
        real += n;
        l->cur_off += n;
        if (l->cur_off == l->cur.aux) {
            wsmbus_ring_consume(&l->rx);
            l->cur_data = NULL;
        }
    }
    if (done < frames) memset(out + (size_t)done * ch, 0, (size_t)(frames - done) * ch * sizeof(float));
    l->stats.frames += real;
    return (int)real;
}

int wsmaudio_poll_control(struct wsmaudio_link *l, float *scalar, int *muted, struct wsmbus_audio_status *status, int *got_status)
{
    struct wsmbus_frame f;
    const uint8_t *p;
    int changed = 0, rc;
    *got_status = 0;
    if (atomic_load(&l->state) != WSMAUDIO_LIVE) return 0;
    while ((rc = wsmbus_ring_peek(&l->rx, &f, &p)) == 1) {
        if (f.type == WSMBUS_AU_VOLUME && f.len >= sizeof(struct wsmbus_audio_volume)) {
            struct wsmbus_audio_volume v;
            memcpy(&v, p, sizeof(v));
            if (v.scalar >= 0.0f && v.scalar <= 1.0f) {
                *scalar = v.scalar;
                *muted = v.muted != 0;
                changed = 1;
            }
        } else if (f.type == WSMBUS_AU_STATUS && f.len >= sizeof(struct wsmbus_audio_status)) {
            memcpy(status, p, sizeof(*status));
            *got_status = 1;
        }
        wsmbus_ring_consume(&l->rx);
    }
    return rc < 0 ? rc : changed;
}

int wsmaudio_send_input_mute(struct wsmaudio_link *l)
{
    if (atomic_load(&l->state) != WSMAUDIO_LIVE) return 0;
    return send_volume(l);
}
