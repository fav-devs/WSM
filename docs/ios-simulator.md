# Driving the iOS Simulator: `wsm sim`

`wsm sim` lets an agent (or a script) tap, swipe, scroll and type in the iOS Simulator running inside the
Mac, take the device's screenshot, and measure the Simulator window's frame rate. Coordinates are
**device points**, the same numbers a SwiftUI or UIKit layout uses; the tool finds the Simulator window and
converts them itself.

```
wsm sim list                                   devices: state, runtime, screen in points, UDID
wsm sim boot "iPhone 16 Pro"                   boot it (waits), open its window without the bezel
wsm sim tap 201 437                            the middle of a 402x874-point screen
wsm sim tap 40 120 --ms 800                    a long press
wsm sim swipe 201 700 201 200 --ms 300
wsm sim scroll down --repeat 5                 shows what is further down (the finger moves up)
wsm sim type "hello@example.com"               or:  type secret.txt | wsm sim type
wsm sim home
wsm sim screenshot --out screen.png            the device's own framebuffer, written on Windows
wsm sim geometry                               where the screen is in the window, and the scale
wsm sim fps --seconds 5 --scroll down          the Simulator window's frames per second while it scrolls
```

Every command takes `--device NAME|UDID`. It is needed only when more than one simulator is booted.

## How it works

```
Windows                         Mac (ssh)                          Mac (logged-in user's session)
wsm sim tap 201 437  --ssh-->   wsmg sim ... -> wsm-agent sim  --spool-->  wsm-agent apps watch  --CGEvent--> Simulator
                                     |  xcrun simctl (list, boot, screenshot)
```

- `wsm sim` on Windows is a thin wrapper (`src/wsm-runtime/src/agent_cli.cpp`, pure part
  `wsm/sim_cli.hpp`). It runs `~/bin/wsmg sim ARGS` over ssh and passes the output and exit code through.
  `screenshot` writes its file on Windows, and `fps --method mirror` samples the desktop mirror on Windows (below).
- The Mac side is the `sim` mode of `wsm-agent` (`src/wsm-guest-agent/wsm_sim.m`, pure part `common/wsm_sim.c`):
  WSM's one signed program with the macOS permissions (`~/bin/wsm-agent`, `com.wsm.agent`,
  [guest-bundle.md](guest-bundle.md), "One executable"). There is no separate simulator helper and nothing
  extra to grant. It talks to CoreSimulator through `xcrun simctl`, which works fine over ssh.
- Input does **not** come from the ssh process. An ssh session can't see windows or post events reliably: a
  process's TCC grants follow the "responsible" app, which over ssh is `sshd`, and `wsm exec` runs in that
  same context. That is why ad-hoc CGEvent scripts worked in one ssh session and not the next. Instead,
  `wsm-agent sim` writes a request to the `ui` spool ([agents.md](agents.md#ui-automation-on-the-mac)). The
  request is carried out by `wsm-agent apps watch` (LaunchAgent `com.wsm.apps`) in the logged-in user's Aqua
  session: the same executable, and so the same Accessibility, Post Event and Screen Recording grants, but a
  process TCC accepts as responsible for itself. The spool has four operations for this
  ([agents.md](agents.md#ui-automation-on-the-mac)): `windows` (an app's on-screen windows and the displays),
  `drag` (a gesture, below), `move` (a window) and `fps` (count a window's frames). Before a gesture or key, the
  agent activates Simulator and raises the target window (`AXRaise`). A drag reports `covered_by` when another
  window is still in front at its first point.

### Gestures

A finger on a phone is sampled at 120 Hz or more, and iOS scrolls with momentum from the speed the finger had when
it lifted. Coarse or uneven input shows as a slow, stuttering scroll (an early version sent one event per
`usleep(8 ms)` from a background LaunchAgent, which macOS stretched to 30-60 ms, and measured 15-25 fps). So:

- **A steady clock.** The agent posts the events on a real-time-priority thread (QoS user-interactive, inside an
  `NSProcessInfo` latency-critical activity, so App Nap and timer coalescing stay out of it) at absolute
  deadlines on a fixed grid, `start + k * period` on the monotonic clock (`mach_wait_until`). A late tick does not
  shift the ones after it; a tick that was missed altogether is skipped. The LaunchAgent is `ProcessType
  Interactive` (it was `Background`, with `Nice 5`). The rate is `--hz`: 120 by default, 10..480, or `display`
  for the refresh rate of the display under the gesture.
- **Pixel-precise positions.** Each event's position is computed for the moment it is posted, not for the tick
  it was planned for, along the path's arc length, as fractional points; the event is created (and so
  timestamped by CoreGraphics) right after. The last tick lands on the end point exactly.
- **An ease curve** (`--ease`): `in-out` for `swipe` (it starts and stops gently, like a drag that ends where it
  ends), `fling` for `scroll` (fast after a short start, then slower, still moving at about half speed when it
  lifts, so iOS carries on with its own momentum: a flick), plus `out` and `linear`. `common/wsm_motion.c` has
  them, unit-tested in `tests/guest/test_motion.c`.
- **Taps** move the pointer to the point and wait 30 ms (a hover, so Simulator sees the pointer there), then press
  and hold 100 ms (60 ms was sometimes too short for iOS). Before the first event the agent checks that Simulator
  is the active app, that its window is the focused (key) window and that it is the window under the point,
  and raises it again (up to 5 times, a few tens of ms apart) until it is. A click on a window that is not key
  only makes it key, which is why the first tap after `boot` used to do nothing. If the check never passes, the
  answer has `"frontmost":false` and `wsm sim` warns. `tap --retry` goes one step further: it watches the window
  (Screen Recording) and taps once more when nothing was drawn within 0.7 s. It is off by default because a tap
  on something that does not redraw would be repeated.

The answer of a gesture says what was sent: `"hz"`, `"events"`, `"late_ms"` (how late the latest event was) and
`"ease"`.

### A window off every display

Simulator remembers where its windows were, also on displays that are no longer attached (one was found at
x = 2560, just right of a 2560-point main display). Before every command that needs the window, `wsm sim` checks
it against the displays. If part of it is off every display, it moves it to the top of the main display's
visible area (centred, below the menu bar) through Accessibility and says so on stderr:

```
wsm sim: iPhone 16 Pro's Simulator window was off-screen (at 2560,100, 456x972); moved it onto the main display, to 1052,25
```

The JSON answer then has `"moved_from"`. A window larger than the display is moved to its top and the note says
to use Window > Fit Screen. `--no-move` leaves it where it is (with a warning).

## Coordinates

`(0,0)` is the top-left of the device screen **as shown**, in its current orientation. `x` runs to the
screen's width in points (402 on an iPhone 16 Pro in portrait, 874 in landscape). Points come from the device
type's `profile.plist` (`mainScreenWidth / mainScreenScale`). `wsm sim list` shows them.

The Simulator window is a title bar (with its toolbar) above the device screen, with no bezel
(`ShowChrome=false`). The screen fills the window's width, so:

```
scale     = window width / device width in points        (window points per device point)
title bar = window height - device height * scale         (measured: never hand-tuned)
screen x  = window x + device x * scale
screen y  = window y + title bar + device y * scale
```

The orientation is whichever one leaves a title bar between 0 and 120 points. Window size (Window > Physical
Size, Point Accurate, Pixel Accurate, or any resize) and the toolbar's height don't matter. A tap outside the
device screen is refused (exit 2) instead of landing in the title bar. `wsm sim geometry [--json]` shows the
result:

```
iPhone 16 Pro (iOS 18.2, 33333333-...)
window 4242 "iPhone 16 Pro – iOS 18.2": 600,80 402x902
title bar 28.0 pt; screen at 600.0,108.0, 402.0x874.0; portrait 402x874 points; 1 window points per device point
```

**The bezel.** With the device frame shown, the window is wider than the screen and the numbers don't fit, so
`wsm sim` refuses with the fix. `wsm sim boot` (and `wsmg sim-tune`, which WSM runs when a Simulator window
appears) set `defaults write com.apple.iphonesimulator ShowChrome -bool false`. Simulator reads that setting
when it starts, so quit and reopen it once. To aim at a window that keeps its bezel anyway, `--title-bar N`
gives the height above the screen. The screen then fills the height left and is centred across the window.

**Screenshots** are in device pixels. Divide by the `scale` that `wsm sim screenshot` prints (`points` in its
answer) to get the point coordinates `tap` takes.

## Commands

| Command | What it does | Defaults |
|---|---|---|
| `list [--json]` | Every available device: state, name, runtime, screen in points, UDID. Booted ones first | |
| `boot NAME\|UDID [--no-open]` | `simctl boot`, then `simctl bootstatus -b` (waits up to 10 min), turns the bezel off, `open -a Simulator --args -CurrentDeviceUDID UDID`, and waits up to 30 s for the window. A name shared by several devices boots the newest runtime | |
| `tap X Y [--ms HOLD] [--retry]` | Hover 30 ms at (X,Y), press, hold, release | 100 ms |
| `swipe X1 Y1 X2 Y2 [--ms N] [--hz N\|display] [--ease E]` | Press, move along the ease curve, release | 300 ms, 120 Hz, `in-out` |
| `scroll up\|down\|left\|right [--repeat N \| --seconds N [--ready]] [--bounce] [--ms N] [--distance F] [--pause MS] [--hz N\|display] [--ease E]` | A centred flick over F of the screen. `down` shows what is below, so the finger moves up. It never starts at an edge, because edge swipes are system gestures. `--seconds N` flings for N seconds instead of N times, in requests of up to 5 s that the agent fills with flings; `--bounce` makes every other fling go the other way; `--ready` prints `wsm-sim: scrolling` on stdout as the first fling goes out | 1, 250 ms, 0.5, 200 ms, 120 Hz, `fling` |
| `type TEXT` / `type --stdin` | Raises the device's window and types on its hardware keyboard: ASCII as US key codes (with a real Shift key), other characters as Unicode key events. Up to 20000 bytes | |
| `home` | Device > Home (`cmd+shift+h`) in that device's window | |
| `screenshot [--out FILE] [--base64]` | `simctl io UDID screenshot`. On Windows, `--out` is a Windows path (default `sim-screenshot-<time>.png` in the current folder). On the Mac without `--out`, the file goes to `~/Library/Caches/WSM/sim/` | |
| `geometry [--json]` | The window, title bar, screen rectangle, orientation and scale | |
| `fps [--seconds N] [--scroll DIR [--one-way] [--hz N] [--ms N] [--pause MS] [--distance F] [--ease E]] [--capture C] [--json]` | Frames per second of the Simulator window, see below | 5 s (1..25); scrolling: back and forth, 120 Hz, 250 ms, 100 ms, 0.5, `fling`; capture `auto` |
| `fps --method mirror [--seconds N] [--interval MS] [--scroll up\|down] [--json]` | Windows only: the desktop mirror's frames, see below | 5 s, 250 ms |

The pointer commands (`tap`, `swipe`, `scroll`, `type`, `home`, `geometry`, `fps`) take `--title-bar N` and
`--no-move`.

The answers are one JSON line, for example:

```
{"ok":true,"device":"iPhone 16 Pro","udid":"3333...","runtime":"iOS 18.2","from":[201,437],"screen_from":[801,545],"ms":100,"hz":120,"events":1,"late_ms":0.00}
```

`type` reports `typed_bytes`, never the text. The agent activity log ([agents.md](agents.md#activity-log)) gets
one line per command, also without the text.

### Which simulator

- No `--device`: the one booted device. If none is booted, the command fails with exit 3. If several are
  booted, it fails with exit 2 and lists them as `name (runtime, UDID)`.
- `--device UDID`: that device. `--device NAME`, case-insensitive: the booted device with that name. When
  two booted devices share a name, use the UDID.
- A device that is booted but has no window on screen (it was booted with `simctl` only, or the window is
  minimized) gives exit 3 with `wsm sim boot UDID` as the fix.
- The window is matched by its title (`iPhone 16 Pro`, `iPhone 16 Pro – iOS 18.2`, `... - 18.2`,
  `... (18.2)`). When two booted devices share a name, the title must also name the runtime. With one booted
  device and one window, that window is used whatever its title says.

### Text

The iOS Simulator turns the Mac keyboard into the device's hardware keyboard by **key code**, so `type` sends
ASCII as US-layout key codes with a real Shift press (`wsm ui type` sends Unicode strings, which Simulator
would read as the letter "a"). Characters outside ASCII are sent as Unicode key events. Whether a given iOS
text field accepts them depends on the Simulator version, so test before relying on them. "Connect Hardware
Keyboard" (I/O > Keyboard) must be on. It is on by default.

## Permissions (TCC)

Nothing beyond WSM's one client, **`/Users/wsm/bin/wsm-agent`**. Everything visual is done by its `apps` mode
(the `com.wsm.apps` LaunchAgent), which needs:

| Grant | For |
|---|---|
| Accessibility | raising the Simulator window, typing |
| Post Event | taps, swipes, keys |
| Screen Recording | window titles (macOS hides every title without it: with one simulator, `wsm sim` still works; with several, it can't tell their windows apart), `fps` and `tap --retry` |

How to grant them:

- **Unattended Macs** get them from `grants.conf` at setup. `wsmg grants` applies them again
  ([unattended-grants.md](unattended-grants.md)).
- **Manually**: on the Mac, open System Settings > Privacy & Security > Accessibility. Click +, press
  Cmd+Shift+G, type `~/bin/wsm-agent`, and switch it on. Do the same under Screen & System Audio Recording.
  Then restart the helper so it picks the grants up: `wsmg agents disable apps; wsmg agents enable apps`.

Without a grant, the command fails with exit 6 and says which grant is missing and how to add it. If the helper
isn't running (nobody is logged in to the Mac, or the `apps` agent is off), it fails with exit 5 and
`wsmg agents enable apps`. `wsmg agent self-check` on the Mac prints `screen=`, `accessibility=` and
`postevent=granted|denied` for wsm-agent as run from that shell. The grant that counts is the one of the LaunchAgent, so the error from `wsm sim`
is the authoritative one.

## `wsm sim fps`

`fps` counts the frames of the **Simulator window on the Mac**. That is the rate at which Simulator draws the
device, independent of the VNC link and of Windows. The counting is done by `wsm-agent apps watch`, the LaunchAgent
com.wsm.apps in the logged-in user's GUI domain (`gui/<uid>`), the same process that posts the taps. `wsmg sim fps`
over ssh only writes the request to that agent's spool (`<support>/ui/`) and reads the answer; it never captures
itself. The agent counts on a queue of its own while it keeps taking gestures. It needs Screen Recording for
wsm-agent (exit 6 without it).

**Which process captured.** Every answer and every capture error names the process that captured and where it runs:
its pid and parent, the launchd job (`XPC_SERVICE_NAME`) and whether `launchctl print gui/<uid>/<job>` shows this
very pid, its audit session with the window-server, console, remote and tty flags, whether it has a GUI session
(`CGSessionCopyCurrentDictionary`), and whether Screen Recording is allowed. For example:

```
captured by: pid 812 (parent 1, uid 501), launchd job com.wsm.apps in gui/501; audit session 100006 (window server: yes, console: yes, remote: no, tty: no); GUI session: on console yes, login done yes; Screen Recording: allowed
```

A process with neither window-server access nor a GUI session does not try: it answers at once that it is not in
the GUI session, with those details. `--json` has them as `"capture_process"`. The agent also writes the same line
to its log when it starts.

How it counts (`--capture`, default `auto`: each in turn until one starts):

| Capture | How | Notes |
|---|---|---|
| `screencapturekit` (`sck`) | A ScreenCaptureKit stream of the window. A frame counts when the window's content changed | macOS 12.3. Up to 240 frames a second, so a 120 Hz display is not capped at 60. It gets 30 s to start (the first start after login can be slow while `replayd` is busy) and must deliver the window's first frame within 2 s more |
| `display-stream` | A CGDisplayStream of the display the window is on, at the display's pixel size. A frame counts when its updated rectangles touch the window | Deprecated since macOS 14, but works where ScreenCaptureKit does not start. 5 s to start and 2 s to send its first frame. A window in front of the Simulator window, updating, would count too |
| `window-server` | The window's picture straight from the window server (`CGSHWCaptureWindowList`, SkyLight, looked up at run time), up to 240 times a second. A frame counts when the picture changed | Does not go through `replayd`, which ScreenCaptureKit waits on (and, on recent macOS, so may the two around it). A private API: it may be missing on some macOS, and then the output says so. A lower bound like `window-poll`, with how many pictures it took a second. 3 s for the first picture |
| `window-poll` | `CGWindowListCreateImage` of the window, up to 240 times a second. A frame counts when the picture changed | A lower bound: it can't count more frames than it takes pictures, and the output says how many it took a second. 3 s for the first picture |

After ScreenCaptureKit or the display stream failed, `auto` skips it for 10 minutes in that agent (and says
`skipped, it failed N s ago (...)`), so a Mac where `replayd` does not answer costs the 30 s once, not every time.
`--capture NAME` always tries NAME.

When ScreenCaptureKit fails, the reason is given with its error domain and code (for example
`... (com.apple.ScreenCaptureKit.SCStreamErrorDomain -3801)`), and the output says what it fell back from. If it
does not start at all, look on every display for a permission prompt from macOS (macOS 15 asks again now and then
whether wsm-agent may keep recording the screen). The ScreenCaptureKit limit of 30 s covers listing the windows and
starting the stream together; `wsm sim fps` waits up to 50 s for the count to begin and says so after 3 s.
`tap --retry` watches the window the same way, with 5 s for ScreenCaptureKit (it holds up the helper meanwhile),
and reports `"watched_with"`.

- `--scroll DIR` flings the screen from the moment the count starts until it ends: the `scroll` gesture, 100 ms
  apart, so iOS's momentum carries across the gaps, and every other fling the other way, so a short list (Settings
  is two screens long) never runs out and stops moving. `--one-way` flings in DIR only. The flings go to the agent
  in requests of up to 5 s that it fills with flings itself (`ui drag --for MS --bounce --pause MS`), so no fling
  waits on a request going back and forth. Without `--scroll` nothing is sent, and an idle screen draws next to no
  frames.
- **moving**: the count in quarter seconds; one with 8 or more frames a second is moving. The output gives the
  moving time and the fps while moving, and warns when a scrolled window drew frames for less than 80% of the count.
- The first 250 ms after the capture started are not counted (ScreenCaptureKit's first frame is the whole window).
- The output says which capture was used, how long it took to start and what it fell back from, then fps, frames,
  frame-interval p50/p95/max, the display's refresh rate, what was sent and a state (`moving` at 8 fps or more,
  else `idle`), and which process captured. `--json` prints the same as one object (`"method"`, `"start_ms"`,
  `"fallback_from"`, `"moving_s"`, `"moving_fps"`, `"polls"` and `"poll_hz"` for the polled captures,
  `"capture_process"`, `"measured":"simulator-window"`).
- `--seconds` is 1..25.

```
> wsm sim fps --seconds 5 --scroll down
method: ScreenCaptureKit (a stream of the window: a frame each time its content changed), on iPhone 16 Pro's Simulator window (window 4711) on the Mac, not WSM's mirror on Windows; started in 0.4 s
fps: 59.6 over 5.00 s (298 frames); frame interval p50 16.7 ms, p95 17.9 ms, max 33.4 ms; display 120 Hz
moving: 5.0 of 5.0 s (100%), 59.6 fps while moving (quarter seconds with 8+ frames a second)
input: 14 fling scrolls down and back at 120 Hz (250 ms each, 100 ms apart, up to 5 s of them per request) for the whole count
state: moving
captured by: pid 812 (parent 1, uid 501), launchd job com.wsm.apps in gui/501; audit session 100006 (window server: yes, console: yes, remote: no, tty: no); GUI session: on console yes, login done yes; Screen Recording: allowed
```

(Illustrative output.) The same works on the Mac: `wsmg sim fps --scroll down`.

### `--method mirror`

`wsm sim fps --method mirror` measures what reaches Windows instead: it samples `frames_rendered` and `uploads` of the Windows
desktop mirror (`GET /api/desktop`, [desktop-mode.md](desktop-mode.md)) every `--interval` ms for `--seconds`.
The mirror renders only when the Mac's screen changes, so its frame rate is the end-to-end display rate (guest
framebuffer -> VNC -> Windows). It is not the app's own Core Animation frame rate, and anything else that moves
on the Mac screen counts too.

- The mirror must be open (`wsm desktop`). Otherwise `fps` says so and exits 1.
- An interval is **moving** when the mirror rendered at least 8 frames per second in it. A blinking text
  cursor (about 2 a second) is idle.
- Output: fps over the whole run, fps while moving (with its minimum and maximum interval), idle time and
  fraction, uploads per second, and a state: `idle` (nothing moved), `moving` (80% or more of the time) or
  `mixed`. `--json` prints the same as one object.
- `--scroll down|up` scrolls the simulator (`wsmg sim scroll DIR --seconds N+2 --bounce --ready`: flings back and
  forth, 100 ms apart, in requests of up to 5 s that the agent fills) on its own ssh session. The scroll prints
  `wsm-sim: scrolling` as its first fling goes out, and the sampling starts then (up to 60 s to get there), so ssh,
  simctl and the window lookup are not counted as idle. The flinging goes on 2 s past the sampling.

```
> wsm sim fps --method mirror --seconds 5 --scroll down
method: WSM's desktop mirror on Windows (frames rendered of the Mac's screen, GET /api/desktop); not the Simulator window (that is the default, --method window)
fps 43.8 over 5.0 s (219 frames; uploads 47.2/s)
moving 4.8 s (95%): 45.1 fps (min 31.0, max 60.0)
idle 0.3 s (5%)
state: moving
```

(Illustrative output. The numbers depend on the GPU path and the Mac's resolution: see
[window-texture-export-feasibility.md](window-texture-export-feasibility.md) and [PERFORMANCE.md](PERFORMANCE.md).)

## Exit codes

| Code | Meaning |
|---|---|
| 0 | done |
| 1 | failed (simctl, Xcode not selected, the bezel is shown, ...) |
| 2 | usage: bad arguments, a point off the screen, several simulators booted without `--device` |
| 3 | not found: no such device, not booted, no window, Simulator not open |
| 5 | WSM's Mac helper (`wsm-agent apps watch`) is not running or did not answer |
| 6 | a TCC grant is missing (see above) |

`wsm`'s own codes (macOS not running, WSM not running, no connection) are the same as for `wsm exec`
([mac-shell.md](mac-shell.md)).

## On the Mac directly

`wsmg sim ...` (or `~/bin/wsm-agent sim ...`) takes the same commands in Terminal or over ssh (`fps` is the window method; the mirror is Windows-only). The
input still goes through `wsm-agent apps watch`, so the same grants apply.

## Files and tests

| Part | Code | Tests |
|---|---|---|
| Windows CLI | `src/wsm-runtime/include/wsm/sim_cli.hpp`, `src/wsm-runtime/src/agent_cli.cpp` | `tests/wsm_sim_cli_tests.cpp` (arguments, fps methods, the Mac command through a real `/bin/sh`, desktop counters, fps numbers) |
| `sim` mode of wsm-agent | `src/wsm-guest-agent/wsm_sim.m` (`sim_main`, dispatched in `wsm_agent_main.m`), `common/wsm_sim.c` | `tests/guest/test_sim.c` (simctl JSON, device choice, window titles, coordinate conversion in portrait, landscape, scaled and bezel windows, scroll paths, arguments, displays and off-screen placement) |
| Gesture clock, ease curves, frame stats | `common/wsm_motion.c` | `tests/guest/test_motion.c` (curve shapes, path sampling, the tick grid and end snap, event counts per rate, frame-interval statistics) |
| Spool ops | `common/wsm_ui.c` (`windows`, `drag`, `move`, `fps`, `--window`, `--keycodes`, `--hz`, `--ease`, `--retry`), `wsm_apps.m` | `tests/guest/test_ui.c` (request JSON, arguments, char to key code, the client round trip with a forked agent) |
| Payload | `build-all.sh` and `Makefile` (linked into wsm-agent), `wsmg sim` | `tests/guest/test-wsmg.sh`, ObjC syntax check `tests/guest/check_objc.sh` |

**Not verified on a Mac or on Windows yet.** All of the above runs on Linux. Not yet observed on a real Mac:
the Simulator's exact window titles on current Xcode releases, `AXRaise` of one Simulator window among several,
the 120 Hz clock's real jitter, the ScreenCaptureKit frame count against Simulator's own frame rate, moving a
window through Accessibility, and how iOS takes the synthetic drag as a touch (taps and scrolls were confirmed
on a Mac with the first version). The title fallback (one device, one window) and `geometry`
are there to make the first two easy to check. `agent_cli.cpp` passes a MinGW `-fsyntax-only -Wall -Wextra`
compile, but has not been built with MSVC or run.
