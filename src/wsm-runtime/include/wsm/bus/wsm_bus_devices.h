/*
 * wsm_bus_devices.h - per-class payloads carried on WSM bus channels (transport: wsm_bus_proto.h; docs/virtual-devices.md).
 * For every class: the DESCRIPTOR sent with DEV_ANNOUNCE (what the Windows device can do), the OPEN parameters (what
 * the Mac side wants) and the frame types on the two rings. Plain C99, little endian, shared by host and guest.
 * Additive changes only within protocol major 1: new fields go at the end and `version` says which are present.
 */
#ifndef WSM_BUS_DEVICES_H
#define WSM_BUS_DEVICES_H
#include <stdint.h>

/* ===== audio (WSMBUS_CLASS_AUDIO_OUT, WSMBUS_CLASS_AUDIO_IN) ====================================================
 * AUDIO_OUT: Mac -> Windows (the Mac's "WSM Audio" speakers, played on a Windows render endpoint).
 *     g2h: AU_PCM (Mac samples); h2g: AU_STATUS, AU_VOLUME (Windows-side volume/mute changes, informational)
 * AUDIO_IN:  Windows -> Mac (a Windows capture endpoint, the Mac's "WSM Audio" microphone).
 *     h2g: AU_PCM (Windows samples, already converted to the Mac's rate); g2h: AU_VOLUME (Mac input mute)
 * Both directions: the CONSUMER owns the clock. The producer never blocks: a full ring drops (counted), an empty ring is
 * played as silence (counted as underrun) - glitches, never stalls. Rate conversion and drift compensation are done on the
 * HOST in both directions (wsm/devices/audio/), so the Mac plug-in stays a simple copier at its nominal rate.
 */
#define WSMBUS_AUDIO_F32 1u   /* float32 little endian, interleaved */
#define WSMBUS_AUDIO_S16 2u   /* int16 little endian, interleaved */

struct wsmbus_audio_desc {       /* DEV_ANNOUNCE descriptor */
    uint32_t version;            /* 1 */
    uint32_t host_rate;          /* Windows endpoint mix rate (Hz), e.g. 48000 */
    uint16_t host_channels;      /* Windows endpoint channels */
    uint16_t flags;              /* WSMBUS_AUDIO_DESC_DEFAULT: this is the Windows default endpoint */
    uint32_t host_period_frames; /* WASAPI period at host_rate */
    char     endpoint[64];       /* Windows friendly name, UTF-8 */
};
#define WSMBUS_AUDIO_DESC_DEFAULT 1u

struct wsmbus_audio_open {       /* OPEN params */
    uint32_t rate;               /* Mac stream rate (Hz): 44100 or 48000 */
    uint16_t channels;           /* 1 or 2 */
    uint16_t format;             /* WSMBUS_AUDIO_F32 */
    uint32_t period_frames;      /* frames per Mac IO cycle (HAL buffer size) */
    uint32_t target_frames;      /* buffered frames the consumer aims for (latency), at `rate` */
};

enum wsmbus_audio_frame {
    WSMBUS_AU_PCM    = 1,   /* aux = frames; ts_ns = sender time of the first frame; payload = interleaved samples */
    WSMBUS_AU_STATUS = 2,   /* payload struct wsmbus_audio_status */
    WSMBUS_AU_VOLUME = 3,   /* payload struct wsmbus_audio_volume */
};
struct wsmbus_audio_status {
    uint32_t queued_frames;      /* consumer-side fill at the moment of sending */
    uint32_t underruns, overruns;
    int32_t  rate_ppm;           /* current drift correction applied by the host (+ = consuming faster) */
    uint32_t endpoint_ok;        /* 0 = Windows device lost / consent denied: the Mac shows silence, not an error */
    uint32_t reserved;
};
struct wsmbus_audio_volume {
    float    scalar;             /* 0..1 */
    uint32_t muted;
};

/* ===== camera (WSMBUS_CLASS_CAMERA) =============================================================================
 * h2g: CAM_FRAME fragments (WSMBUS_FF_FIRST .. WSMBUS_FF_LAST; aux = frame number); the FIRST fragment starts with
 *      struct wsmbus_cam_frame. CAM_STATE when the Windows camera stops/starts (privacy shutter, consent revoked).
 * g2h: CAM_CTRL (start / stop streaming; the host keeps the Windows camera closed while not streaming, so its light is off).
 */
#define WSMBUS_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define WSMBUS_FMT_NV12 WSMBUS_FOURCC('N', 'V', '1', '2')
#define WSMBUS_FMT_MJPG WSMBUS_FOURCC('M', 'J', 'P', 'G')
#define WSMBUS_FMT_YUY2 WSMBUS_FOURCC('Y', 'U', 'Y', '2')
#define WSMBUS_CAM_MAX_FORMATS 24u

struct wsmbus_cam_format {
    uint32_t fourcc;
    uint16_t width, height;
    uint32_t fps_num, fps_den;   /* frame rate = num / den */
};
struct wsmbus_cam_desc {         /* DEV_ANNOUNCE descriptor */
    uint32_t version;            /* 1 */
    uint32_t nformats;           /* <= WSMBUS_CAM_MAX_FORMATS */
    char     model[64];
    struct wsmbus_cam_format formats[WSMBUS_CAM_MAX_FORMATS];
};
struct wsmbus_cam_open {         /* OPEN params: one of the announced formats */
    struct wsmbus_cam_format format;
    uint32_t max_fragment;       /* largest fragment payload the guest wants (0 = ring max) */
};
enum wsmbus_cam_frame_type {
    WSMBUS_CAM_FRAME = 1,
    WSMBUS_CAM_STATE = 2,        /* payload uint32_t: 1 streaming, 0 stopped, 2 Windows refused (consent / in use) */
    WSMBUS_CAM_CTRL  = 3,        /* payload uint32_t: 1 start, 0 stop */
};
struct wsmbus_cam_frame {        /* at the start of the FIRST fragment */
    uint32_t fourcc;
    uint16_t width, height;
    uint32_t bytes;              /* total image bytes that follow across the fragments */
    uint32_t stride;             /* NV12/YUY2: bytes per row of the first plane; MJPG: 0 */
    uint64_t capture_ns;         /* host clock of the capture (Media Foundation sample time mapped to QPC ns) */
};

/* ===== HID (WSMBUS_CLASS_HID) ===================================================================================
 * The guest kext consumes these channels itself and publishes one IOHIDDevice per channel (docs/virtual-devices.md).
 * h2g: HID_INPUT (payload = one input report, report ID first if the descriptor uses IDs)
 * g2h: HID_OUTPUT (LEDs, rumble: an output report the Mac sent to the device)
 */
#define WSMBUS_HID_KIND_KEYBOARD 1u
#define WSMBUS_HID_KIND_MOUSE    2u
#define WSMBUS_HID_KIND_GAMEPAD  3u
#define WSMBUS_HID_KIND_OTHER    4u
#define WSMBUS_HID_REPORT_DESC_MAX 2048u
#define WSMBUS_HID_REPORT_MAX      64u

struct wsmbus_hid_desc {         /* DEV_ANNOUNCE descriptor, followed by report_desc_len bytes of HID report descriptor */
    uint32_t version;            /* 1 */
    uint32_t kind;               /* WSMBUS_HID_KIND_* */
    uint16_t vendor_id, product_id;   /* of the Windows device, or WSM's own for synthesized ones */
    uint32_t version_number;
    uint32_t country_code;
    uint16_t primary_usage_page, primary_usage;
    uint32_t max_input_report;   /* bytes, <= WSMBUS_HID_REPORT_MAX */
    uint32_t report_desc_len;    /* <= WSMBUS_HID_REPORT_DESC_MAX */
};
enum wsmbus_hid_frame {
    WSMBUS_HID_INPUT  = 1,
    WSMBUS_HID_OUTPUT = 2,
};

/* ===== status (WSMBUS_CLASS_STATUS) =============================================================================
 * h2g: STATUS_JSON, a small UTF-8 JSON object (<= 4 KiB), e.g. {"wifi":{"ssid":"Home","signal":78,"connected":true}}.
 * Read by the Companion's menu-bar item; purely cosmetic (no networking goes through it).
 */
enum wsmbus_status_frame { WSMBUS_STATUS_JSON = 1 };

/* ===== window pictures (WSMBUS_CLASS_WINDOW) ====================================================================
 * Window mode without the ssh tunnel (docs/window-bus.md). The channel is a pipe for the existing wsm_winshot serve
 * protocol (src/wsm-runtime/include/wsm/winshot_protocol.hpp): the same bytes that crossed TCP, in ring frames. Nothing
 * of the picture format changes, so the host's FrameDecoder and the guest helper are reused as they are.
 * In the guest, wsm-winbus (src/wsm-guest-agent/window/) opens the channel and relays it to wsm_winshot's 127.0.0.1 port.
 *   h2g: WIN_RESET (aux = session: start of a host session; the relay drops any older connection to wsm_winshot)
 *        WIN_BYTES (aux = session; payload = command bytes: "PROTO 3\n", "SUB ...\n", "PLACE ...\n")
 *   g2h: WIN_BYTES (aux = session; payload = the helper's output: HELLO, frames, STAT, PLACE answers)
 *        WIN_RESET (aux = session: the relay's connection to wsm_winshot for that session ended, or could not open)
 * A frame whose aux is not the receiver's current session is stale and skipped. Both directions are reliable streams:
 * a producer waits for room (the frame protocol has partial frames that need their base, so nothing may be dropped).
 */
struct wsmbus_window_desc {      /* DEV_ANNOUNCE descriptor */
    uint32_t version;            /* 1 */
    uint32_t flags;              /* WSMBUS_WIN_DESC_* */
    uint32_t max_chunk;          /* largest WIN_BYTES payload the host sends or wants (0 = ring max) */
    uint32_t reserved;
};
#define WSMBUS_WIN_DESC_LZ4 1u   /* the host decodes LZ4 frames (winshot PROTO 3) */

struct wsmbus_window_open {      /* OPEN params */
    uint32_t version;            /* 1 */
    uint32_t relay_port;         /* the guest port the relay forwards to (informational: logs, `wsm bus`) */
};
enum wsmbus_window_frame {
    WSMBUS_WIN_BYTES = 1,
    WSMBUS_WIN_RESET = 2,
};

#ifdef __cplusplus
static_assert(sizeof(struct wsmbus_audio_desc) == 80, "audio desc");
static_assert(sizeof(struct wsmbus_audio_open) == 16, "audio open");
static_assert(sizeof(struct wsmbus_cam_format) == 16, "cam format");
static_assert(sizeof(struct wsmbus_cam_frame) == 24, "cam frame");
static_assert(sizeof(struct wsmbus_hid_desc) == 32, "hid desc");
static_assert(sizeof(struct wsmbus_window_desc) == 16, "window desc");
static_assert(sizeof(struct wsmbus_window_open) == 8, "window open");
#endif
#endif /* WSM_BUS_DEVICES_H */
