# Multi-display Desktop mode (one real Mac display per Windows monitor)

Status: code, unit tests and the live checks listed under "What was verified" (see the end of the page). **Off by default.** It is
experimental: the monitors you do not use keep working exactly as before.

## What it does

Desktop mode normally shows the main Mac display in one window on one monitor. **Span all** stretches that one display over several
monitors. With *extra Mac displays* on, Desktop mode opens **one borderless window per Windows monitor and each shows its own Mac
display**: macOS sees real second and third screens, each window gets its own menu bar, Dock-free desktop and Spaces, and the pointer
goes to the screen it is on.

Span all is unchanged and is still chosen with `--span` / the toolbar. A request with a span ignores the extra displays.

## Head plan

The virtual GPU (`reims-graphics-pci`) is created by reims-ctl with `displays=4,connected=1`: four heads, only head 0 connected at
boot. Heads are plugged and unplugged at run time with one QMP property write (`qom-set connected <mask>`).

| Head | Use | VNC | Plugged |
|---|---|---|---|
| 0 | main screen | `:15` (`-vnc 127.0.0.1:15,display=gfx`) | always |
| 1 | canvas of window mode ([canvas-display.md](canvas-display.md)) | `:16` (`head=1`) | in window mode |
| 2 | extra Mac display 1 | `:17` (`head=2`) | in Desktop mode, when the feature is on |
| 3 | extra Mac display 2 | `:18` (`head=3`) | the same |

The VNC servers of heads 2 and 3 can only be added at VM start, like the canvas's: `RuntimeHost::apply_profile` adds
`-vnc 127.0.0.1:17,display=gfx,head=2` (and `:18`, `head=3` for two extras) to vm.toml's extra args **only when the setting is on**. With
it off the arguments are exactly as before. `restart_needed` in the API says that the running VM lacks the servers. Until the restart the
extra windows read QMP `screendump` of their head (about 10 frames a second); after it, VNC.

The canvas and the extra displays never need to coexist: Desktop mode tears the canvas down (it unplugs head 1) and the multi display
waits for that before it touches the `connected` mask. When Desktop mode closes the extra heads are unplugged first (windows closed,
sources stopped, `qom-set connected`), and only then the canvas may plug head 1 again.

## Settings

| Where | What |
|---|---|
| `runtime\config\second-display.json` | `{"mode":"off|auto|on","count":1,"main_monitor":-1,"displays":[{"monitor":-1,"width":0,"height":0},{...}]}` |
| `GET\|POST /api/settings/second-display` | any subset of the fields; the old `{"enabled":true}` still means `auto`. Answers `{ok, settings, restart_needed, vnc:{head2,head3}, monitors[], plan:{main, monitors[], sizes[]}, state}` |
| `wsm.toml` | `[vm.display.extra]` `mode`, `count`, `main_monitor`, `monitor_1`, `monitor_2`, `size_1`, `size_2` ([wsmfile.md](wsmfile.md)) |
| CLI | `wsm display [status]`, `wsm display on --count 2 --monitors 0,1 --size1 1920x1080 --size2 auto`, `wsm display off`; `wsm desktop --single` opens one display although the feature is on |
| Manager | Devices > Displays > "Extra Mac displays for Desktop mode" (Off / Auto / On, 1 or 2 extra) |

* **mode**: `off` = nothing changes. `auto` and `on` behave the same when a second monitor exists and the heads can be plugged; `on` is
  the explicit "I want it" (the state says why when it cannot). One Windows monitor: no extra displays (Desktop mode opens as always).
* **count**: 1 or 2 extra displays; more would need more heads than the device has. With fewer extra monitors than `count`, only the
  monitors there are are used.
* **main_monitor**: the Windows monitor that shows head 0. `-1` (default) is the **primary** monitor. An explicit `wsm desktop --monitor N`
  names it for that open.
* **monitor index order**: indexes are `EnumDisplayMonitors` order (the same as `wsm desktop --monitor N`; `GET /api/settings/second-display`
  lists them with their position). The extra displays take the monitors that are not head 0's, in index order: extra display 1 (head 2) on the
  lowest free index, extra display 2 (head 3) on the next. `displays[i].monitor` (or `monitor_1`, `monitor_2`) picks one explicitly; an
  invalid or already used index falls back to the automatic choice. On the owner's PC the enumeration is right 1080p (0), left 1080p
  (1), primary 1440p (2): head 0 is on monitor 2 (primary), head 2 on monitor 0, head 3 on monitor 1.

### Per-display size and its limits

The device has **one** property for all four heads, `resolution=`, read **only at VM start**: either one size for every head or
`W0xH0,W1xH1,W2xH2,W3xH3` (one per head; another count is refused when QEMU realizes the device; checked on a scratch QEMU: the list form is
accepted, a list of 7 values is refused). With the feature on, `RuntimeHost::apply_profile` writes the list: head 0 = the Mac display
setting (Settings > Mac display), head 1 = the same size (the canvas wants it), heads 2 and 3 = `size_1` / `size_2`, or by default what
the Mac-display "auto" rule gives for the Windows monitor that shows it (the monitor's pixels at 100-124 % scaling, its size in points
at 125-174 %). Honest limits:

* A size is fixed until the next VM start; changing a size in the settings applies after a restart of macOS (`restart_needed` only reports
  the missing VNC servers, not a size change).
* The sizes assume the plan the settings and the monitors give **at VM start**. A different monitor at open time (an explicit `--monitor`)
  shows a Mac display of another size: the window letterboxes it (scale `fit`) and the picture is not pixel-exact.
* macOS offers modes up to that size at 1x only (no HiDPI) on this GPU.
* Sizes are 640..8192 per side; width and height come together. The frame buffer wants even sizes (rounded down).

## How a Desktop open with extra displays runs

`WindowStreamer::desktop_open` computes the plan, opens head 0's window on the main monitor exactly as before, and starts `MultiDisplay`
(`multi_display.cpp`) on its own thread:

1. wait (up to 8 s) until the canvas has unplugged head 1;
2. `qom-get display-changes` (must be true), `qom-get connected`, one `qom-set connected` that adds the bits of heads 2 (and 3): one 1-2 s freeze
   of the main display, not one per head;
3. wait for the helper's `DISPLAYS` to list them (display ids are the main id + head: `836014528 + N`, measured);
4. **arrange** them in macOS like the Windows monitors (below);
5. a frame source per head (VNC `:17`/`:18` if it listens, else QMP screendump of that head), wait for the first frame (10 s, then fall back
   to screendumps);
6. one borderless `DesktopWindow` per extra monitor (no toolbar, no entry notice, same scale/filter/keyboard options as head 0's), a
   present thread feeds each window its head's dirty rectangles.

A failure at any step is logged (`logs\window-stream.log`, lines `multi-display:`) and shown in `GET /api/desktop` (`multi.state`
and `why`); head 0's window keeps working alone.

### Arrangement

`sd::arrange` mirrors the Windows layout: the displays are chained flush left to right in the order of their Windows x, head 0 stays at
(0,0) in the Mac's global space, the vertical offset follows the Windows offset but always keeps at least 120 points of shared edge
(macOS refuses a detached display). It is sent to the guest with the helper command **`ARRANGE <id>,<x>,<y>;...`** (a new mode of
`wsm-agent winshot`, `CGConfigureDisplayOrigin` for the session, HELLO says `arrange=1`). Without the helper command the host keeps
whatever arrangement macOS chose (it reorders displays when heads plug: measured, a plugged head 2 first landed at x=5120 and then
swapped with head 1); the pointer routing reads the real bounds from `DISPLAYS`, so clicks land right either way, only dragging a window
from one monitor to the next follows macOS's order.

### Pointer and keyboard

The usb-tablet maps its 0..32767 axes over **the display the Mac cursor is on** and cannot cross displays ([canvas-display.md](canvas-display.md),
"Pointer"; `input-send-event`'s `head` argument is ignored, measured). Each window reports its pointer as 0..32767 across its picture; the
host turns it into a global Mac point with the real bounds of that head, and `canvas::PointerTracker` decides whether the cursor must
change displays first: then the input queue carries a `P` item, the input thread sends **`WARP x y`** to the helper (waits for `WARPED`),
sends one tablet value 64 units off (QEMU drops a repeated value), and then the real position. The same path serves head 0's window while
the extra displays are routed. Keyboard events go to the Mac from whichever window has focus (the system-key hook is installed by the
focused window only); focus changes release held keys and buttons as in single-window mode. A drag cannot continue from one window into
another (the mouse capture belongs to the first window).

### Closing, plugging out, monitors that go away

* Closing any of the windows (or Alt+F4, the toolbar's Close, Ctrl+Alt+M, the API) leaves Desktop mode: the extra windows close, the
  sources stop, heads 2 and 3 are unplugged (`qom-set connected`, two QMP calls of at most 2.5 s each), then the per-app windows return.
* A Windows monitor that is unplugged while the windows are open: each window refits itself (`WM_DISPLAYCHANGE`), nothing blocks; the
  windows of a missing monitor end up on another monitor. Close and reopen Desktop mode to get a new plan.
* If the Mac's display list loses a head, the supervisor logs it and keeps running; pointer events for a head with no display are not
  routed (they fall back to the single-display mapping).
* A QMP that does not answer on close: the heads stay connected until the next VM start (logged).

## Safety

* Off by default; with it off no code path changes (the extra args, the resolution value, `queue_abs`, the streamer are as before).
* The canvas (head 1) is not touched by this feature; window mode works as before. The two never run at once.
* Everything slow (plug, DISPLAYS, arrange, first frames) runs on the multi-display thread; the Desktop window of head 0 opens at once.
* Never changes the VM's RAM, disk, balloon or other QEMU arguments.

## Unit tests

`wsm_second_display_tests` (settings, QEMU arguments, monitor assignment, sizes, the resolution list, arrangement, pointer routing over
`DISPLAYS`), `wsm_canvas_tests` (ARRANGE protocol), `wsm_wsmfile_tests` (`[vm.display.extra]` plan, export, fixtures),
`wsm_device_settings_tests` (the new arguments are WSM's and are regenerated, not kept as foreign).

## What was verified, and what was not

Verified: unit tests (above); the Manager project builds; wsmd/wsm deployed and `GET/POST /api/settings/second-display` answers with the
owner's three monitors (enumeration: right 1080p = 0, left 1080p = 1, primary 1440p = 2) and the plan head 0 -> monitor 2, head 2 -> 0,
head 3 -> 1; a scratch QEMU accepts `resolution=2560x1440,2560x1440,1920x1080,1920x1080` with `displays=4` (a list of 7 values is refused);
on the live Mac a hot-plugged head 2 appeared as a third 2560x1440 `Reims Display` with id main + 2 (and macOS reshuffled the x positions);
`wsm_winshot.m` with ARRANGE passes `clang -fsyntax-only` on the Mac.

**Not verified** (the Mac stopped answering ssh and the window reporter right after the deploy, QEMU idle, so the live run did not happen):
the VM restart with `-vnc :17/:18` and the size list, frames from `:17`/`:18`, the windows on the monitors, pointer routing, ARRANGE
(the installed helper has no `arrange=1`; the new wsm-agent was not installed), Span and the canvas after a multi-display session.
Test plan: `wsm display on --count 2`, stop and start macOS, wait for the helper HELLO, `wsm display` (`vnc.head2/head3` true),
`wsm desktop`, `GET /api/desktop` (`multi.state` = `ready`), screenshot the virtual screen, click on each monitor, `wsm desktop --close`
(heads unplugged: `reims-ctl displays wsm-default`), then window mode and `wsm desktop --span all`.
