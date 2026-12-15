/*
 * wsm_audio_link.h - the real-time half of the "WSM Audio" HAL plug-in: moving samples between CoreAudio's IO cycle and
 * one bus channel (docs/virtual-devices.md, "Audio"). Plain C11, no system calls, no allocation, no locks: it runs on
 * coreaudiod's IO thread. The rest of the plug-in (wsm_audio_plugin.c) opens and closes channels on a worker thread.
 *
 * Threads, per link:
 *   IO thread      wsmaudio_io_begin / _out_write or _in_read / wsmaudio_io_end; it alone uses the ring it reads or
 *                  writes PCM on, and the OUT link's tx (volume frames are written there, before PCM).
 *   worker thread  wsmaudio_link_attach / _quiesce (open and close), _poll_control (the OUT link's rx: host status and
 *                  Windows volume), _send_input_mute (the IN link's tx).
 * The rings live in memory the kext maps into coreaudiod. Before the worker closes a channel it calls _quiesce, which
 * waits until no IO cycle is inside the rings: the kext keeps the mapping until that close (docs/wsm-bus.md,
 * "Closing a channel a process has mapped"), so the IO thread never touches unmapped memory.
 *
 * Both directions are plain copiers at the Mac's nominal rate: rate conversion and clock drift are handled by the host
 * (src/wsm-runtime/include/wsm/devices/audio/bridge.hpp). An empty ring plays silence, a full one drops: never blocks.
 */
#ifndef WSM_AUDIO_LINK_H
#define WSM_AUDIO_LINK_H
#include <stdint.h>
#ifdef __cplusplus   /* the Linux tests drive it from C++ (same layout on clang and gcc) */
#include <atomic>
#define WSMAUDIO_ATOMIC(T) std::atomic<T>
#else
#include <stdatomic.h>
#define WSMAUDIO_ATOMIC(T) _Atomic T
#endif
#include "wsm_bus_devices.h"
#include "wsm_bus_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

enum wsmaudio_link_state { WSMAUDIO_DOWN = 0, WSMAUDIO_LIVE = 1, WSMAUDIO_CLOSING = 2 };

struct wsmaudio_stats {
    uint64_t frames;        /* frames moved */
    uint64_t underruns;     /* IN: cycles (partly) filled with silence; OUT: n/a */
    uint64_t drops;         /* OUT: cycles the ring had no room for */
    uint64_t bad_frames;    /* malformed PCM frames skipped */
};

struct wsmaudio_link {
    WSMAUDIO_ATOMIC(int) state;              /* enum wsmaudio_link_state */
    WSMAUDIO_ATOMIC(int) io_busy;            /* IO thread inside the rings */
    struct wsmbus_ring_view rx, tx;
    struct wsmbus_audio_open fmt;   /* what was asked for at OPEN */
    /* IN: the PCM frame being consumed (payload stays in the ring until fully used) */
    struct wsmbus_frame cur;
    const uint8_t *cur_data;
    uint32_t cur_off;               /* frames already used from `cur` */
    int prebuffering;               /* IN: play silence until `target_frames` are queued */
    uint32_t chunk_bytes;           /* IN: ring bytes of one host chunk (period_frames), for the level estimate */
    /* volume: the Mac side's current value; seq bumps on change, IO thread sends when sent_seq differs */
    WSMAUDIO_ATOMIC(uint32_t) vol_seq;
    WSMAUDIO_ATOMIC(uint32_t) vol_bits;      /* float scalar, as bits */
    WSMAUDIO_ATOMIC(uint32_t) vol_muted;
    uint32_t vol_sent_seq;
    struct wsmaudio_stats stats;    /* written by the IO thread; read racily for display */
};

/* Worker: point the link at an open channel's rings. fmt = the OPEN parameters. The link starts LIVE. */
void wsmaudio_link_attach(struct wsmaudio_link *l, const struct wsmbus_ring_view *rx, const struct wsmbus_ring_view *tx,
                          const struct wsmbus_audio_open *fmt);
/* Worker: stop the IO thread from touching the rings (waits at most one IO cycle). The link is DOWN afterwards. */
void wsmaudio_link_quiesce(struct wsmaudio_link *l);

/* IO thread: returns 1 if the rings may be used during this cycle; then wsmaudio_io_end() must follow. */
int  wsmaudio_io_begin(struct wsmaudio_link *l);
void wsmaudio_io_end(struct wsmaudio_link *l);

/* OUT (Mac speakers -> Windows): queue `frames` interleaved float32 frames (fmt.channels). ts_ns: host-clock time of the
   first frame if known (0 otherwise). Also sends a pending volume change first. Returns 0, 1 (dropped) or < 0 (ring broken:
   the worker should close the channel). */
int wsmaudio_out_write(struct wsmaudio_link *l, const float *samples, uint32_t frames, uint64_t ts_ns);
/* IN (Windows microphone -> Mac): fill `frames` frames into `out` (interleaved float32, fmt.channels), silence where
   nothing is queued. Returns frames that were real audio, or < 0 (ring broken). */
int wsmaudio_in_read(struct wsmaudio_link *l, float *out, uint32_t frames);

/* Any thread: record the Mac-side volume/mute (OUT: forwarded to the Windows session by the IO thread; IN: by
   wsmaudio_send_input_mute on the worker). */
void wsmaudio_set_volume(struct wsmaudio_link *l, float scalar, int muted);

/* Worker, OUT link only: drain host->Mac control frames. Returns 1 and fills *scalar and *muted if Windows changed the session
   volume (to be reflected in the Mac's volume control), 0 if not, < 0 if the ring is broken. *status gets the last
   AU_STATUS if any (status->endpoint_ok = 0: the Windows device is gone; the Mac keeps playing into silence). */
int wsmaudio_poll_control(struct wsmaudio_link *l, float *scalar, int *muted, struct wsmbus_audio_status *status, int *got_status);
/* Worker, IN link only: send the current mute state if it changed. */
int wsmaudio_send_input_mute(struct wsmaudio_link *l);

#ifdef __cplusplus
}
#endif
#endif
