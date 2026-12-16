// Seeing and using the Mac screen for agents (`wsmg ui`, docs/agents.md): guest side, the pure part (no
// AppKit, unit-tested on Linux in tests/guest/test_ui.c).
//
// An ssh session can't see the screen or post events, and the TCC grants (Accessibility, Screen Recording)
// belong to `wsm_apps watch`, which runs in the user's Aqua session. So `wsm_apps ui ...` (the client, run
// over ssh) writes a request to <support>/ui/<id>.req and waits for <id>.resp; the watch agent takes
// requests every 0.1 s, does them, and answers.
//
//   request   {"v":1,"id":"..","op":"tree|click|type|key|screenshot|windows|drag|move|fps","app":"<bundle>"?,
//              "window":N?, ...op fields}
//   response  {"ok":true, ...}  or  {"ok":false,"error":"..","code":N}
//
// Requests older than WSM_UI_TTL_MS are dropped unanswered: the client has given up by then.
#ifndef WSM_UI_H
#define WSM_UI_H
#include <stddef.h>
#include <stdint.h>
#include "wsm_json.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_UI_TTL_MS       (30LL * 1000)
#define WSM_UI_MAX_REQ      (256u * 1024u)    // bytes of a request document
#define WSM_UI_MAX_TEXT     20000u            // bytes of text to type
#define WSM_UI_MAX_RESP     (64u * 1024u * 1024u)
#define WSM_UI_MAX_PATH     16                // drag: waypoints
#define WSM_UI_MAX_DRAG_MS  10000             // drag: the longest gesture

// windows: the app's on-screen windows (number, title, bounds) and the displays, for tools that aim inside one
//          window (wsmg sim). drag: a pointer gesture along waypoints (one point: press and hold, a tap), posted on a
//          clock of hz events a second (common/wsm_motion.h). move: puts one of the app's windows at x,y.
//          fps: counts the frames one window shows for ms milliseconds (ScreenCaptureKit, else a fallback; answered
//          when done; <id>.started appears once counting has begun).
typedef enum { WSM_UI_TREE, WSM_UI_CLICK, WSM_UI_TYPE, WSM_UI_KEY, WSM_UI_SHOT, WSM_UI_WINDOWS, WSM_UI_DRAG, WSM_UI_MOVE, WSM_UI_FPS,
               WSM_UI_NOPS } wsm_ui_op;
#define WSM_UI_FPS_MIN_MS 500
#define WSM_UI_FPS_MAX_MS 25000

// fps --capture: a wsm_capture (common/wsm_motion.h).
#define WSM_UI_FPS_START_MS 30000            // how long the agent waits for ScreenCaptureKit to start

// fps: the agent marks the request as counting (<id>.started); a client that drives the window meanwhile starts
// then. wsm_ui_started: 1 when marked. wsm_ui_poll and wsm_ui_cancel remove the mark.
int wsm_ui_mark_started(const char *support, const char *id);
int wsm_ui_started(const char *support, const char *id);

// Exit codes of `wsm_apps ui` (and the "code" of a failed response).
enum { WSM_UI_EXIT_FAIL = 1, WSM_UI_EXIT_USAGE = 2, WSM_UI_EXIT_NOTFOUND = 3, WSM_UI_EXIT_NOAGENT = 5, WSM_UI_EXIT_NOGRANT = 6 };

typedef struct {
    char id[65];
    int op;
    char app[256];          // bundle id, "" = the frontmost app (screenshot: "" = the whole screen)
    int depth, max_nodes;   // tree: 1..30, 1..3000
    char target[128];       // click: an element id from the tree ("0.2.5"), or ""
    int has_xy;             // click: at x,y (screen points, top-left origin); move: the window's new top-left
    double x, y;
    int right, dbl;         // click: right button, double click
    char *text;             // type (malloc'ed, <= WSM_UI_MAX_TEXT bytes, UTF-8)
    char keys[65];          // key: "cmd+shift+t"
    int max_px;             // screenshot: the longest side of the picture, 200..4096
    long window;            // click, drag, type, key: raise this window (a CGWindowID of `app`) first; 0 = none.
                            // move, fps: the window (required)
    int keycodes;           // type: ASCII as US key codes (apps that read key codes, like the iOS Simulator)
    int npath;              // drag: 1..WSM_UI_MAX_PATH waypoints (screen points, top-left origin)
    double path[WSM_UI_MAX_PATH][2];
    int ms;                 // drag: the gesture's length (one point: how long it is held), 0..WSM_UI_MAX_DRAG_MS;
                            // fps: how long to count, WSM_UI_FPS_MIN_MS..WSM_UI_FPS_MAX_MS
    int hz;                 // drag: events a second (wsm_motion_hz_valid; 0 = 120, WSM_MOTION_HZ_DISPLAY = the display's)
    int ease;               // drag: a wsm_ease, -1 = linear
    int retry;              // drag with one point (a tap) and a window: tap once more if the window showed no new
                            // frame within 0.7 s (needs Screen Recording)
    int capture;            // fps: a wsm_capture
    int for_ms;             // drag with 2+ points: make the stroke again and again until this long has passed
                            // (0 = once), up to WSM_UI_MAX_DRAG_MS; one request, so no round trip between strokes
    int bounce;             // drag with for_ms: every other stroke goes back along the path
    int pause_ms;           // drag with for_ms: between strokes, 0..WSM_UI_MAX_PAUSE_MS
} wsm_ui_req;
#define WSM_UI_MAX_PAUSE_MS 2000

const char *wsm_ui_op_name(int op);
int wsm_ui_op_from_name(const char *name);   // -1 when unknown
void wsm_ui_req_init(wsm_ui_req *r);         // defaults: depth 12, max_nodes 400, max_px 1568, ease -1
void wsm_ui_req_free(wsm_ui_req *r);

// "0", "0.12.3": dot-separated child indexes, at most 32 levels. 1 when valid.
int wsm_ui_target_valid(const char *t);
// The request as JSON (malloc'ed), or NULL when it is not valid.
char *wsm_ui_req_json(const wsm_ui_req *r);
// 0 and r filled (free with wsm_ui_req_free) for a valid request; -1 otherwise.
int wsm_ui_req_parse(const char *json, size_t len, wsm_ui_req *r);

// The client's command line: argv[0] is the op ("tree", "click", ...), then its flags:
//   tree       [--app B] [--depth N] [--max N]
//   click      [--app B] (--id ID | --at X,Y) [--right] [--double]
//   type       [--app B] (TEXT | --stdin)          (*wants_stdin set: the caller reads stdin into r->text)
//   key        [--app B] COMBO
//   screenshot [--app B] [--max PX] [--base64 | --out FILE]
//   windows    --app B
//   drag       [--app B] [--window N] --at X,Y [--at X,Y ...] [--ms N] [--hz N|display] [--ease E] [--retry]
//              [--for MS [--bounce] [--pause MS]]
//   move       --app B --window N --to X,Y
//   fps        --app B --window N [--ms N] [--capture C]     (default 5000)
// click, type and key also take --window N (needs --app); type takes --keycodes.
// 0 and r filled, or -1 with err set. out_mode: 0 = print the picture's path, 1 = --base64, 2 = --out.
int wsm_ui_parse_args(int argc, const char *const *argv, wsm_ui_req *r, int *wants_stdin, int *out_mode,
                      char *out_file, size_t out_file_len, char *err, size_t errlen);

// ---- the process that captures (fps): is it in the logged-in user's GUI session?
// A capture from a process outside it (an ssh session, a job in the user's background domain) gets nothing from
// WindowServer or replayd. fps answers say which process counted and where it runs.
#define WSM_AU_INITIAL         0x0001ull   // <bsm/audit_session.h> AU_SESSION_FLAG_*
#define WSM_AU_GRAPHIC_ACCESS  0x0010ull
#define WSM_AU_TTY             0x0020ull
#define WSM_AU_REMOTE          0x1000ull
#define WSM_AU_CONSOLE_ACCESS  0x2000ull
typedef struct {
    int pid, ppid, uid;
    char label[128];        // the launchd job (XPC_SERVICE_NAME), "" when not started by launchd as a job
    int gui_domain;         // `launchctl print gui/<uid>/<label>` names this pid: 1; names no or another pid: 0; unknown: -1
    int audit_ok;           // getaudit_addr worked
    unsigned asid;
    unsigned long long aflags;
    int cg_session;         // CGSessionCopyCurrentDictionary: 1 = there is one (a window server session), 0 = none
    int on_console, login_done;   // from it (-1 = not said)
    int screen_capture;     // CGPreflightScreenCaptureAccess: 1/0, -1 unknown
} wsm_ui_proc;
// 0 when it clearly can't capture: no GUI session (CGSessionCopyCurrentDictionary) and no window server access in
// its audit session (or none known). 1 otherwise.
int wsm_ui_proc_gui(const wsm_ui_proc *p);
// One line for people: "pid 812, launchd job com.wsm.apps in gui/501; audit session 100006 (window server: yes, ...)".
void wsm_ui_proc_text(const wsm_ui_proc *p, char *out, size_t n);
// ,"capture_process":{...}
void wsm_ui_proc_json(const wsm_ui_proc *p, wsm_buf *b);
// The pid in `launchctl print` output ("\tpid = 812"), or 0 when it has none.
int wsm_ui_launchctl_pid(const char *text);

// ---- the spool
// The client: writes <support>/ui/<id>.req atomically (r->id must be set and valid). 0 or -1.
int wsm_ui_put(const char *support, const wsm_ui_req *r);
// The agent: the oldest waiting request (its file is removed). 1 = r filled, 0 = none. Stale and
// invalid requests are removed on the way.
int wsm_ui_take(const char *support, int64_t now_ms, wsm_ui_req *r);
// The agent: <support>/ui/<id>.resp, atomically. 0 or -1.
int wsm_ui_respond(const char *support, const char *id, const char *json, size_t len);
int wsm_ui_respond_error(const char *support, const char *id, int code, const char *message);
// The client: 1 and *out (malloc'ed, NUL-terminated) once the answer is there (it is removed); 0 when there
// is none yet. -1 when the answer is not readable.
int wsm_ui_poll(const char *support, const char *id, char **out, size_t *len);
// The client gave up: removes the request and any answer.
void wsm_ui_cancel(const char *support, const char *id);
// The client's whole round trip: checks that the agent is alive, gives r a fresh id, writes it, waits up to
// timeout_ms for the answer. 0 and *out (malloc'ed) = the answer document (it may still say "ok":false);
// otherwise WSM_UI_EXIT_NOAGENT (agent not running or no answer) or WSM_UI_EXIT_FAIL, with err set.
int wsm_ui_call(const char *support, wsm_ui_req *r, int timeout_ms, char **out, size_t *len, char *err, size_t errlen);
// The first half of wsm_ui_call, for a client that does other things while the agent works (poll with wsm_ui_poll,
// give up with wsm_ui_cancel): checks the agent, gives r a fresh id, writes it. 0, or WSM_UI_EXIT_NOAGENT /
// WSM_UI_EXIT_FAIL with err set.
int wsm_ui_start(const char *support, wsm_ui_req *r, char *err, size_t errlen);
// "<now>-<pid>-<n>": unique per process and call.
void wsm_ui_new_id(char *out, size_t n, int64_t now_ms);
// Removes pictures in <support>/ui older than max_age_ms (the agent, now and then). Returns how many.
int wsm_ui_prune(const char *support, int64_t now_ms, int64_t max_age_ms);
// <support>/ui/<id>.png. 0 or -1.
int wsm_ui_png_path(char *out, size_t outlen, const char *support, const char *id);

// ---- keys
#define WSM_MOD_CMD   0x00100000u   // the CGEventFlags masks
#define WSM_MOD_SHIFT 0x00020000u
#define WSM_MOD_OPT   0x00080000u
#define WSM_MOD_CTRL  0x00040000u
#define WSM_MOD_FN    0x00800000u
// "cmd+shift+t", "return", "f5", "ctrl+opt+left": exactly one key, any modifiers, case-insensitive.
// Key codes are the US ANSI ones (kVK_*). 0 and *keycode/*flags, or -1.
int wsm_key_parse(const char *combo, uint16_t *keycode, uint32_t *flags);
// One printable ASCII character (space..~), \n, \r and \t as a US ANSI key code and the shift it needs.
// 0, or -1 for anything else (the caller sends those as Unicode text).
int wsm_char_key(unsigned ch, uint16_t *keycode, uint32_t *flags);

// ---- the accessibility tree
typedef struct wsm_ui_node {
    int index;                 // its place among its parent's AXChildren (ids are built from these)
    const char *role, *subrole, *title, *value, *desc, *ident;   // may be NULL
    int has_frame;
    double x, y, w, h;         // screen points, top-left origin
    int enabled, focused, has_press;
    size_t n;                  // children: in kids, or (kids NULL) only counted, shown as "more"
    struct wsm_ui_node *kids;
} wsm_ui_node;

// {"app":..,"pid":..,"nodes":N,"truncated":bool,"tree":[...]} with the top-level nodes (the app's
// children) in "tree". Each node: {"id":"0.2","role":"AXButton","title":..,"value":..,"desc":..,
// "frame":[x,y,w,h],"enabled":false?,"focused":true?,"children":[...]}. Empty strings and default flags
// are left out; strings are cut to 300 bytes. Stops at depth/max_nodes (truncated true). malloc'ed.
char *wsm_ui_tree_json(const char *app, long pid, const wsm_ui_node *top, size_t n, int depth, int max_nodes);

#ifdef __cplusplus
}
#endif
#endif
