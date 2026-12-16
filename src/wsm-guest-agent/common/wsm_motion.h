// Pointer gestures that look like a finger, and frame-rate statistics: the pure part (no AppKit, unit-tested on
// Linux in tests/guest/test_motion.c). Used by the apps mode of wsm-agent for `wsmg ui drag` and `wsmg sim`
// (docs/ios-simulator.md).
//
// A gesture is posted on a fixed clock: tick k is at start + k * period (period = 1 s / hz, default 120 Hz), slept
// to with an absolute deadline, never a relative sleep that drifts. At each tick the position is computed for the
// time it actually is (so a late tick lands where the finger would be by then, not where it should have been),
// as ease(elapsed / duration) of the path's length, with sub-point precision.
#ifndef WSM_MOTION_H
#define WSM_MOTION_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_MOTION_HZ_DEFAULT 120
#define WSM_MOTION_HZ_MIN     10
#define WSM_MOTION_HZ_MAX     480
#define WSM_MOTION_HZ_DISPLAY (-1)   // "the display's refresh rate" (the agent asks the display; 120 when it can't tell)
#define WSM_MOTION_MAX_PTS    16

// How the finger's progress along the path goes over time.
//   linear  even speed (`wsmg ui drag`'s default)
//   in-out  starts and ends at rest: a swipe that stops where it ends (no momentum)
//   out     starts fast and slows to a stop
//   fling   speeds up briefly, then slows, and lifts while still moving (at about half its top speed): a flick.
//           The app takes over with its own deceleration (iOS scroll momentum)
typedef enum { WSM_EASE_LINEAR, WSM_EASE_INOUT, WSM_EASE_OUT, WSM_EASE_FLING, WSM_EASE_N } wsm_ease;

const char *wsm_ease_name(int ease);            // NULL when unknown
int wsm_ease_from_name(const char *name);       // -1 when unknown
// Progress (0..1) at time fraction u (clamped to 0..1). Non-decreasing; 0 at 0 and 1 at 1.
double wsm_ease_apply(int ease, double u);

// Length of the polyline pts[0..n-1].
double wsm_path_length(const double (*pts)[2], int n);
// The point at fraction f (0..1, clamped) of the polyline's length. One point (or a path of length 0): that point.
void wsm_path_at(const double (*pts)[2], int n, double f, double *x, double *y);

// 1 when hz is WSM_MOTION_HZ_MIN..WSM_MOTION_HZ_MAX or WSM_MOTION_HZ_DISPLAY (0 also: the default).
int wsm_motion_hz_valid(int hz);
// The rate a request means: 0 -> the default; WSM_MOTION_HZ_DISPLAY -> display_hz when that is plausible
// (WSM_MOTION_HZ_MIN..WSM_MOTION_HZ_MAX), else the default.
int wsm_motion_hz_resolve(int hz, double display_hz);
uint64_t wsm_motion_period_ns(int hz);
// The first tick strictly after now: start + k * period with k >= 1 (missed ticks are skipped, not queued).
uint64_t wsm_motion_next_tick(uint64_t start_ns, uint64_t period_ns, uint64_t now_ns);
// The deadline of the next event of a gesture that runs from start_ns for duration_ns: the next tick, or the end when
// that tick is past it or within half a period of it (no sliver of a step at the end). Equal to start + duration
// for the last event.
uint64_t wsm_motion_deadline(uint64_t start_ns, uint64_t period_ns, uint64_t duration_ns, uint64_t now_ns);
// The finger's position at elapsed_ns of a gesture of duration_ns (0: the end at once). 1 when the gesture is
// over at that time (the position is then the last point).
int wsm_motion_point(const double (*pts)[2], int n, int ease, uint64_t elapsed_ns, uint64_t duration_ns, double *x, double *y);
// The whole gesture as the agent would post it on time: the positions at ticks 1..K (the last at the end
// exactly). Count (<= max), for tests and dry runs.
int wsm_motion_plan(const double (*pts)[2], int n, int ease, int duration_ms, int hz, double (*out)[2], int max);

// Frame times (ns, ascending) of a window measured from from_ns to to_ns.
typedef struct {
    int frames;                       // frames in [from, to)
    double seconds, fps;
    double p50_ms, p95_ms, max_ms;    // gaps between frames (nearest rank); max also counts the edges of the span
    double moving_s, moving_fps;      // the span in quarter seconds; one with at least WSM_MOVING_FPS frames a
                                      // second counts as moving: their total length, and the frames a second in them
} wsm_frame_stats;
#define WSM_MOVING_BIN_MS 250
#define WSM_MOVING_FPS    8           // the same line as Windows' desktop-mirror measurement (sim_cli.hpp kMovingFps)
// 0, or -1 when to <= from.
int wsm_frame_stats_of(const uint64_t *t_ns, int n, uint64_t from_ns, uint64_t to_ns, wsm_frame_stats *out);

// How a window's frames are counted (wsm-agent apps, `ui fps --capture`). auto = each in this order until one
// works. screencapturekit: an SCStream of the window, a frame when its content changed. display-stream: a
// CGDisplayStream of the window's display, a frame when its update touches the window. window-server: the window's
// picture straight from the window server (CGSHWCaptureWindowList, not through replayd) as fast as it goes, a frame
// when it differs from the last. window-poll: the same with CGWindowListCreateImage. The two polled ones are lower
// bounds: they can't count more frames than they take pictures.
typedef enum { WSM_CAPTURE_AUTO, WSM_CAPTURE_SCK, WSM_CAPTURE_DISPLAY, WSM_CAPTURE_SERVER, WSM_CAPTURE_POLL, WSM_CAPTURE_N } wsm_capture;
const char *wsm_capture_name(int c);          // "auto", "screencapturekit", "display-stream", "window-server", "window-poll""
int wsm_capture_from_name(const char *name);  // -1 when unknown ("sck" is short for screencapturekit)

#ifdef __cplusplus
}
#endif
#endif
