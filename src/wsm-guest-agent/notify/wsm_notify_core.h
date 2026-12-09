// Mac notification -> Windows: the pure (platform-independent) part of the notification tap.
//
//   * configuration: <support>/notifications (switch + privacy options, see wn_config_parse),
//   * decoding of one usernoted `record.data` blob (binary plist, plain or NSKeyedArchiver),
//   * the JSON object of the host contract and its `N <base64(json)>` line,
//   * rate limiting and content de-duplication.
// No I/O except the state file helpers; unit-tested on Linux (tests/guest/test_notify.c).
#ifndef WSM_NOTIFY_CORE_H
#define WSM_NOTIFY_CORE_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { WN_CONTENT_FULL, WN_CONTENT_TITLE, WN_CONTENT_NONE } wn_content;

#define WN_MAX_LIST 32
#define WN_MAX_BUNDLE 128
// The host's limits (src/wsm-runtime/include/wsm/notify_rules.hpp): a PNG icon of at most 256 KB,
// a whole `N` line of at most 512 KB. Bigger icons are left out; a line that would still be too
// long is rebuilt without its icon.
#define WN_MAX_ICON_B64 (((256u * 1024u + 2u) / 3u) * 4u)
#define WN_MAX_LINE     (512u * 1024u)

typedef struct {
    int enabled;                    // first line "on" (anything else, or no file: off)
    wn_content content;             // content=full|title|none (privacy), default full
    int icons;                      // icons=on|off, default on
    char deny[WN_MAX_LIST][WN_MAX_BUNDLE]; size_t ndeny;     // deny=a,b   never forward these apps
    char allow[WN_MAX_LIST][WN_MAX_BUNDLE]; size_t nallow;   // allow=a,b  only these (when set)
    int burst;                      // rate=<burst>/<per minute>, default 8/30
    int per_minute;
    int per_app_burst;              // per-app: at most this many in per_app_window_ms (4 / 10 s)
    int per_app_window_ms;
} wn_config;

void wn_config_default(wn_config *c);
// Parses the switch file. Format (UTF-8 text, '#' comments, blank lines ignored):
//   on                       <- first meaningful line: on | off
//   content=title            <- full (title, subtitle, body) | title (title only) | none (app name only)
//   icons=off
//   deny=com.apple.ScreenTimeAgent,com.example.chatty
//   allow=com.apple.mail     <- optional allow-list
//   rate=8/30
// Unknown keys are ignored (forward compatible). Returns 0.
int wn_config_parse(wn_config *c, const char *text, size_t n);
int wn_app_allowed(const wn_config *c, const char *bundle);

typedef struct {
    char *bundle, *title, *subtitle, *body;   // malloc'ed UTF-8 or NULL
    double date;                               // seconds since 2001-01-01 UTC (Mac absolute time)
    int has_date;
} wn_record;

// Decodes a record.data blob. Returns 0 on success (at least one of title/subtitle/body/bundle
// found), -1 otherwise. Free with wn_record_free.
int wn_record_from_plist(const uint8_t *buf, size_t len, wn_record *out);
void wn_record_free(wn_record *r);
// Debug view of any binary plist (`wsm_notify --dump`): an indented JSON-like text. malloc'ed.
char *wn_plist_dump(const uint8_t *buf, size_t len);

// "2026-12-09T10:00:00Z" from Mac absolute time.
void wn_iso8601(double mac_abs, char out[32]);
// The contract JSON {id,bundle,app,title,subtitle,body,time_iso[,icon_png_b64]}, honouring the
// privacy setting. app_name may be NULL (the bundle id's last component is used). icon_b64 may be
// NULL or is left out when icons are off. Returns a malloc'ed string.
char *wn_build_json(const wn_config *c, const char *id, const wn_record *r, const char *app_name,
                    const char *icon_b64, double now_mac_abs);
// "N " + base64(json). malloc'ed.
char *wn_build_line(const char *json);

typedef struct {
    double tokens;
    int64_t last_ms;
    struct { char bundle[WN_MAX_BUNDLE]; int64_t times[16]; int n; int64_t used; } per[64];
    int64_t clock;            // LRU counter for per[]
    unsigned dropped;         // notifications dropped since the last summary
} wn_limiter;

void wn_limiter_init(wn_limiter *l, const wn_config *c, int64_t now_ms);
// 1 = forward it, 0 = over the limit (counted in l->dropped).
int wn_limiter_take(wn_limiter *l, const wn_config *c, const char *bundle, int64_t now_ms);

typedef struct { uint64_t h[64]; int64_t t[64]; int pos; } wn_dedup;
// 1 if the same app posted the same title/subtitle/body within window_ms (records it otherwise).
int wn_dedup_seen(wn_dedup *d, const wn_record *r, int64_t now_ms, int window_ms);

// State file (<support>/notify-state): the highest rec_id handled, so a restart neither replays
// history nor loses notifications that arrived while the tap was down. -1 when absent/invalid.
int64_t wn_state_read(const char *path);
int wn_state_write(const char *path, int64_t rec_id);

// Mac absolute time <-> Unix time.
#define WN_MAC_EPOCH 978307200.0

#ifdef __cplusplus
}
#endif
#endif
