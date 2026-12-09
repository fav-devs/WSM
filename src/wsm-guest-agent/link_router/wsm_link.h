// URL routing core for "WSM Link Router.app" and the OPENURL command (docs/link-router.md).
// Pure C99 + POSIX, no macOS APIs: the decisions are unit-tested on Linux (tests/guest/test_link.c).
//
// Inputs
//   <support>/link-rules.json     user rules (optional; see link-rules.example.json)
//   <support>/link-handlers.json  the Mac's previous default apps, saved by install-link-router.sh
//   <support>/link-guard          URLs received from Windows (OPENURL) in the last few seconds
//   <support>/host-seen           touched by the bridge while a Windows host is listening
// A link clicked in the Mac either goes to Windows (a "U" line in the outbox) or opens in a Mac
// app; it never goes back to Windows if Windows just sent it (loop guard), and it is never opened
// with the router itself (that would loop inside the Mac).
#ifndef WSM_LINK_H
#define WSM_LINK_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WL_SELF_BUNDLE   "com.wsm.linkrouter"
#define WL_MAX_URL       32768      // longer URLs are not routed at all (opened in the Mac)
#define WL_MAX_WINDOWS_URL 2048     // the host refuses longer U URLs (link_rules.hpp::check_url)
#define WL_MAX_RULES     256
#define WL_BUNDLE_LEN    256
#define WL_SCHEME_LEN    32

typedef enum { WL_ACT_WINDOWS = 1, WL_ACT_MAC, WL_ACT_APP } wl_action_kind;

typedef struct {
    wl_action_kind kind;
    char bundle[WL_BUNDLE_LEN];      // WL_ACT_APP only
} wl_action;

typedef struct {
    // Match fields; NULL = not part of this rule. All present fields must match.
    char *scheme;                    // lower case, exact
    char *host;                      // lower case; "example.com" = it + subdomains, "*.example.com" =
                                     // subdomains only, "=example.com" = exactly (as the host's rules)
    char *prefix;                    // the normalized URL starts with this (case-sensitive)
    char *contains;                  // the normalized URL contains this (ASCII case-insensitive)
    wl_action action;
} wl_rule;

typedef struct {
    wl_rule rules[WL_MAX_RULES];
    size_t nrules;
    wl_action default_action;        // for schemes in windows_schemes when no rule matches
    int loop_guard_seconds;          // 0 disables the guard
    int queue_when_disconnected;     // 1: send to Windows even if no host was seen recently
    char mac_browser[WL_BUNDLE_LEN]; // "" = use the saved handler / Safari
    char windows_schemes[8][WL_SCHEME_LEN];
    size_t nwindows_schemes;
    // scheme -> bundle id for action "mac" (rules file entries win over saved handlers)
    char handler_scheme[32][WL_SCHEME_LEN];
    char handler_bundle[32][WL_BUNDLE_LEN];
    size_t nhandlers;
    char warnings[1024];             // rules that were skipped and why ("" when none)
} wl_config;

typedef struct {
    char scheme[WL_SCHEME_LEN];      // lower case
    char host[256];                  // lower case, without userinfo/port/brackets; "" if none
} wl_url;

typedef enum { WL_TO_WINDOWS = 1, WL_TO_MAC } wl_target;

typedef struct {
    wl_target target;
    char bundle[WL_BUNDLE_LEN];      // WL_TO_MAC: the app to use; "" = any handler except the router
    char reason[160];                // for logs and `wsm-guest-agent route --dry-run`
} wl_decision;

// Defaults: windows for http/https/mailto/tel (what the host opens), guard 15 s, mac when no host
// is listening. Rules also accept the host's shape {"match": "<host>", "target": "mac|windows"}.
void wl_config_defaults(wl_config *c);
// Parses link-rules.json text into c (call wl_config_defaults first). Invalid rules are skipped and
// listed in c->warnings. Returns 0, or -1 if the document is not a JSON object (c keeps defaults).
int wl_config_parse(wl_config *c, const char *json, size_t n, char *err, size_t errlen);
// Adds saved handlers (link-handlers.json: {"http": "com.apple.Safari", ...}) that the rules did
// not already set. Returns 0 or -1 (ignored by callers: handlers are only a preference).
int wl_handlers_parse(wl_config *c, const char *json, size_t n);
// Loads both files from support. Missing files are fine (defaults). Returns 0, or -1 if the
// rules file exists but is invalid (err is set; c holds the defaults).
int wl_config_load(wl_config *c, const char *support, char *err, size_t errlen);
void wl_config_free(wl_config *c);

// Splits scheme and host. Returns 0, or -1 if url has no valid scheme ("[a-zA-Z][a-zA-Z0-9+.-]*:").
int wl_url_parse(const char *url, wl_url *out);
// True if url is a single line of printable ASCII (no spaces, no controls), <= WL_MAX_URL bytes.
int wl_url_clean(const char *url);
// Loop-guard key: the URL with scheme and host lower-cased and one trailing "/" removed.
int wl_loop_key(const char *url, char *out, size_t outlen);
// Scheme allow-list for OPENURL (host -> Mac): http, https, mailto, tel, itms-apps, itms-beta,
// macappstore, x-apple.systempreferences.
int wl_openurl_allowed(const char *url);
// Valid bundle identifier for "app:<id>": 1..255 of [A-Za-z0-9.-], not starting with '.'.
int wl_bundle_valid(const char *s);

// The routing decision for a link clicked in the Mac.
//   guard_hit       the URL arrived from Windows within the loop-guard window
//   host_connected  a Windows host is listening (see wsm_host_seen_age_ms)
void wl_decide(const wl_config *c, const char *url, int guard_hit, int host_connected, wl_decision *d);
// The Mac app for a URL Windows asked the Mac to open (OPENURL): "app:" rules apply, "windows"
// rules do not (Windows already decided). Never returns the router itself.
void wl_decide_openurl(const wl_config *c, const char *url, wl_decision *d);

// Loop guard file. record: remember key now (entries older than window are pruned, at most 64
// kept). check: 1 if key was recorded within window_s seconds before now_ms, else 0.
int wl_guard_record(const char *support, const char *key, int64_t now_ms, int window_s);
int wl_guard_check(const char *support, const char *key, int64_t now_ms, int window_s);

#ifdef __cplusplus
}
#endif
#endif
