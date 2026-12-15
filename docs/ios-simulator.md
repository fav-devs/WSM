# Driving the iOS Simulator: `wsm sim`

`wsm sim` lets an agent (or a script) tap, swipe, scroll and type in the iOS Simulator running inside the
Mac, take the device's screenshot, and measure how smoothly the picture reaches Windows. Coordinates are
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
wsm sim fps --seconds 5 --scroll down          frames per second on Windows while it scrolls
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
  `screenshot` and `fps` do part of their work on Windows (below).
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
  process TCC accepts as responsible for itself. The spool has two operations for this:
  `windows` (an app's on-screen windows with number, title and bounds) and `drag` (press, follow waypoints at an
  even speed with an event about every 8 ms, release; with one point it is a press-and-hold). Before a gesture
  or key, the agent activates Simulator and raises the target window (`AXRaise`). A drag reports `covered_by`
  when another window is still in front at its first point.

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
| `tap X Y [--ms HOLD]` | Press at (X,Y), hold, release | 60 ms |
| `swipe X1 Y1 X2 Y2 [--ms N]` | Press, move evenly, release | 300 ms |
| `scroll up\|down\|left\|right [--repeat N] [--ms N] [--distance F] [--pause MS]` | A centred swipe over F of the screen. `down` shows what is below, so the finger moves up. It never starts at an edge, because edge swipes are system gestures | 1, 250 ms, 0.5, 200 ms |
| `type TEXT` / `type --stdin` | Raises the device's window and types on its hardware keyboard: ASCII as US key codes (with a real Shift key), other characters as Unicode key events. Up to 20000 bytes | |
| `home` | Device > Home (`cmd+shift+h`) in that device's window | |
| `screenshot [--out FILE] [--base64]` | `simctl io UDID screenshot`. On Windows, `--out` is a Windows path (default `sim-screenshot-<time>.png` in the current folder). On the Mac without `--out`, the file goes to `~/Library/Caches/WSM/sim/` | |
| `geometry [--json]` | The window, title bar, screen rectangle, orientation and scale | |
| `fps [--seconds N] [--interval MS] [--scroll up\|down] [--json]` | Windows only, see below | 5 s, 250 ms |

The pointer commands (`tap`, `swipe`, `scroll`, `type`, `home`, `geometry`) take `--title-bar N`.

The answers are one JSON line, for example:

```
{"ok":true,"device":"iPhone 16 Pro","udid":"3333...","runtime":"iOS 18.2","from":[201,437],"screen_from":[801,545],"ms":60}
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
| Screen Recording | window titles. macOS hides every title without it. With one simulator, `wsm sim` still works. With several, it can't tell their windows apart |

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

`fps` measures what actually reaches Windows: it samples `frames_rendered` and `uploads` of the Windows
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
- `--scroll down|up` scrolls the simulator (`wsm sim scroll ... --repeat`) on its own ssh session while
  sampling. Sampling starts 1 s after the swipes are sent, so ssh and the window lookup are not counted as idle.

```
> wsm sim fps --seconds 5 --scroll down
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

`wsmg sim ...` (or `~/bin/wsm-agent sim ...`) takes the same commands in Terminal or over ssh, except `fps`. The
input still goes through `wsm-agent apps watch`, so the same grants apply.

## Files and tests

| Part | Code | Tests |
|---|---|---|
| Windows CLI | `src/wsm-runtime/include/wsm/sim_cli.hpp`, `src/wsm-runtime/src/agent_cli.cpp` | `tests/wsm_sim_cli_tests.cpp` (arguments, the Mac command through a real `/bin/sh`, desktop counters, fps numbers) |
| `sim` mode of wsm-agent | `src/wsm-guest-agent/wsm_sim.m` (`sim_main`, dispatched in `wsm_agent_main.m`), `common/wsm_sim.c` | `tests/guest/test_sim.c` (simctl JSON, device choice, window titles, coordinate conversion in portrait, landscape, scaled and bezel windows, scroll paths, arguments) |
| Spool ops | `common/wsm_ui.c` (`windows`, `drag`, `--window`, `--keycodes`), `wsm_apps.m` | `tests/guest/test_ui.c` (request JSON, arguments, char to key code, the client round trip with a forked agent) |
| Payload | `build-all.sh` and `Makefile` (linked into wsm-agent), `wsmg sim` | `tests/guest/test-wsmg.sh`, ObjC syntax check `tests/guest/check_objc.sh` |

**Not verified on a Mac or on Windows yet.** All of the above runs on Linux. Not yet observed on a real Mac:
the Simulator's exact window titles on current Xcode releases, `AXRaise` of one Simulator window among several,
and how iOS takes the synthetic drag as a touch. The title fallback (one device, one window) and `geometry`
are there to make the first two easy to check. `agent_cli.cpp` passes a MinGW `-fsyntax-only -Wall -Wextra`
compile, but has not been built with MSVC or run.
