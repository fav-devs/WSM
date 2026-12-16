# Window mode: resizing, resize speed, sharpness, size feedback loop

> Transport: pictures can now skip the ssh tunnel and use the WSM bus. See [window-bus.md](window-bus.md).

Window mode shows each Mac window as its own Windows window. This page covers four problems with it:

1. The resize edges could not be found.
2. Resizing was slow.
3. Windows looked soft on a 2560x1440 monitor.
4. Windows jittered after a magnify or zoom.

For each one it gives the cause, what changed, and how to check it on the PC. The older, still valid
background is in [window-resize.md](window-resize.md): Snap, Maximize, PLACE through Accessibility, and the
EdgePlanner.

The causes below come from reading the code: nothing was measured on a real Mac for this change. The PC side
should confirm them with the statistics in step 2 before and after.

## 1. No resize affordance

**Cause.** The Windows window is a borderless `WS_POPUP` with no `WS_THICKFRAME`, and
`WS_EX_NOREDIRECTIONBITMAP` because the picture comes from DirectComposition. `WM_NCHITTEST` already
returned `HTLEFT`, `HTRIGHT` and the other edge codes, and `SC_SIZE` started the size loop. But
`DefWindowProc` gives the sizing cursors only to windows with a sizing frame, and nothing handled
`WM_SETCURSOR`, so the pointer stayed an arrow over the edges. The grips were also hard to hit:

- they were 5 px wide;
- the top grip was 3 px;
- the left and right grips did not start until 52 px below the top.

**Change** (`src/wsm-compositor/src/compositor.cpp`, `include/wsm/window_resize.hpp`):

- `WM_SETCURSOR` shows `IDC_SIZEWE`, `IDC_SIZENS`, `IDC_SIZENWSE` and `IDC_SIZENESW` for the grip under the
  pointer.
- `WM_NCHITTEST` uses `resize::hit_test`, which is unit tested. The grips are invisible and sit just inside the
  window's edge. At 100 % scaling they are:
  - 6 px on the sides and bottom;
  - 4 px at the top, because the Mac title bar starts right below it and a press there moves the window;
  - 16 px corner grips along each edge.

  All of these grow with the monitor's DPI (`GetDpiForWindow`). On a tiny window the grips take at most a third
  of a side, so the middle of the window stays usable.
- The window now has `WS_MAXIMIZEBOX`. With it, Win+Up and the window menu's Maximize work, and so does the Snap
  Layouts flyout over the green button, which reports `HTMAXBUTTON` (the lights are drawn by the host over the AX rects, `traffic_lights.hpp`; hit-testing is local, red and yellow act through `WINBTN`, yellow also minimises the Windows window and the taskbar restore sends `WINBTN restore`; a window without AX buttons gets no host lights and its title bar is clicked as pointer input). Maximized and snapped windows keep
  their size (see `windows_placed_it`).
- An edge drag stops at the Mac's screen size (`set_guest_screen`, fed from the `S` line). Before, a drag past
  that size was clamped by the Mac and the window jumped back.

## 2. Resizing was slow

**Path of one resize step:**

1. Windows `WM_SIZING`.
2. `WindowStreamer::on_resize_drag`: a pointer move on the Mac window's edge, so macOS resizes live itself.
3. macOS re-lays out the app.
4. `wsm_winshot` captures the window (`CGWindowListCreateImage`) and diffs it by rows.
5. The frame crosses the ssh tunnel.
6. `WinshotClient` decodes it.
7. `capture_loop` presents it.
8. DirectComposition draws it.

**Causes, by stage:**

| Stage | What it cost |
| --- | --- |
| Transfer | Every frame of a changing size is a whole frame. It was sent as raw BGRA through ssh (encrypted): 8.3 MB per 1920x1080 frame, about 250 MB/s at 30 fps. That is more than an ssh tunnel moves, so the frame rate fell to what the tunnel allows. This is the most likely bottleneck. |
| Host copies | Each frame was copied 4 or 5 times on the CPU: `take`, the alpha pass, corner rounding, the row diff, the `frames_by_win_` copy and the thumbnail copy. With the native resample pass on, it was also uploaded twice. |
| Swap chain | `ResizeBuffers` ran for every frame size. With the native pass, a second swap chain was rebuilt for every size too. |
| Drawing | `frame_view` drew the frame at `min(window list size, frame size)`. The window list comes at about 20 Hz, so a newer, bigger frame was cut to the older size: it looked like the window lagged even when frames had arrived. |
| Guest | `PLACE` (Accessibility) ran on the helper's only thread, so no frames went out while an app re-laid out. Every `PLACE` also listed all of the app's AX windows again. |

**GPU.** The vGPU running on the RX 5700 does not appear in this path. Window frames are captured by the
window server and drawn by the compositor on the RTX 3060. If the statistics show `capture` as the slow stage,
then the Mac's own drawing and the vGPU matter.

**Changes:**

- Statistics are collected per window, once a second.
  - Turn them on with `WSM_WINDOW_STATS=1`. They are written to `logs\window-stats.log`.
  - Or ask for them with `wsm window-stats [--watch]`, or `GET /api/window-stats?keep=30`, which collects for
    30 s.
  - They report:
    - fps;
    - MB/s of pixels and MB/s on the wire;
    - guest capture and encode times (the helper's `STAT` messages);
    - transfer, queue, prepare (CPU) and present times;
    - resize round trip: from a size asked of the Mac to the first frame of that size shown;
    - sizes coalesced;
    - the slowest stage.
- Frames are compressed: `PROTO 3` uses formats 3 and 4, the LZ4 raw block from Compression.framework on the
  guest. A frame is only sent compressed when that saves at least 10 %, so video stays raw. UI pixels usually
  shrink 5 to 20 times.
  - The host falls back to `PROTO 2` for good if LZ4 data ever fails to decode.
  - `WSM_WINSHOT_LZ4=0` turns compression off.
  - An old helper answers `PROTO 3` as `PROTO 2`, because it clamps the version.
- The Windows window gives instant feedback. While an edge is dragged, and for 1.5 s after, the last frame is
  scaled to the window on the GPU. Once the Mac's frame of the new size arrives the scale is about 1 again.
  - `WSM_RESIZE_PREVIEW=fill` draws the frame 1:1 on its own background colour instead.
  - `WSM_RESIZE_PREVIEW=none` restores the old behaviour.
- While a window is being sized:
  - the newest frame's own size is used, not the window list's;
  - swap chain buffers are allocated in 256 px steps and shown with `SetSourceSize`, so there is no
    `ResizeBuffers` per frame;
  - there is no native-pass upload and no thumbnail copy;
  - there is no `frames_by_win_` copy.
- Resize requests are coalesced: only the newest size waits, never a queue (`resize::LatestOnly` and the
  per-window `place_req_`).
- Optional live resize through Accessibility (`WSM_LIVE_RESIZE=ax`). The Mac window follows the Windows edge
  with `PLACE` requests, one in flight at a time, instead of a pointer drag on its edge. The default stays the
  pointer drag, because there macOS resizes live with the app's own limits. Compare the two with the stats.
- On the guest (`wsm_winshot`), `PLACE` runs on its own serial queue, so frames keep flowing. The window's AX
  element is cached and checked with `_AXUIElementGetWindow` before each use. Replies are written under the
  socket's write lock.

SkyLight/CGS was considered. It can move a window and change its order, but it cannot make another app re-lay
itself out at a new size: only the app itself or Accessibility can. So Accessibility with a cached element is
the fast, supported way to resize, and the pointer drag is the fallback.

## 3. Soft picture: the Mac display was fixed at 1920x1080

**Cause.** reims-graphics-pci gets its resolution when the VM starts, and macOS is offered one mode, so
`DISPLAY` cannot go above it. Without `-global reims-graphics-pci.resolution`, the Mac screen is 1920x1080. On a
2560x1440 monitor at 100 % every Mac window is therefore drawn for a 1920-wide screen. The Windows window also
cannot be larger than that screen.

**Change:** a new setting, Settings > Devices > Mac display resolution:

- `runtime/config/guest-display.json`;
- `GET` and `POST /api/vm/guest-display` (alias `/api/settings/guest-display`);
- `wsm guest-display [auto|device|1080p|1440p|4k|hidpi|WxH]`.

The modes (`include/wsm/guest_display.hpp`, unit tested):

| Mode | Mac screen size |
| --- | --- |
| `auto` (default) | The largest monitor. Its pixels at 100-124 % scaling, so 1 Mac pixel = 1 Windows pixel. Its size in points at 125-174 %, shown at the Windows scale as before. Its pixels at 175 % and above. |
| `device` | No argument: the device default, 1920x1080. |
| `1080p`, `1440p`, `4k` | Fixed sizes. |
| `hidpi` | Twice the monitor's size in points. Sharpest, but 4 times the pixels to capture. |
| `custom` | Your own width and height. |

`RuntimeHost::apply_profile` adds `-global reims-graphics-pci.resolution=WxH` to the VM's extra arguments at
the next macOS start. It logs `Mac display: WxH (why)` to `logs\runtime.log`.

If there is no setting file, a size set earlier with `scripts/set-guest-display.ps1` is kept as `custom`.

`GET` returns:

- `setting`;
- `resolved` (what this setting means on these monitors);
- `current` (what vm.toml has);
- `restart_required`;
- `monitors` (pixels and scale);
- `modes`.

The capture is pixel-exact when the frame density times the UI scale is 1. That is the case with `auto` at
100 %. DComp then draws with an identity transform; otherwise the native bicubic pass is used, as before. Above
100 % the Windows window keeps the Windows scale, and DPI changes are not treated as resizes (see 4).

## 4. Magnify / zoom: the window kept adjusting back

**Cause.** Two loops fed each other:

- When the Windows window was larger than the Mac could be, the Mac clamped it. This happens with Maximize or
  Snap on a 2560 monitor with a 1920 guest, or with a size the app refuses. `SizeSync` remembered a refusal for
  only 5 s and an echo for only 1.2 s. After that, the next window-list update asked the Mac again: `PLACE`,
  clamp, ask again. That is the jitter.
- `WM_WSM_RESCALE` (a UI scale change) used `SetWindowPos` without the `applying` guard. A scale change was
  therefore sent to the Mac as a user resize.

**Change.** There is now one decision, `sync::reconcile_mac_report` (`window_sync.hpp`). The compositor uses it,
and the tests drive it with a fake guest:

- Windows is authoritative for a size it just chose: a drag, Snap, Maximize or Win+arrows.
- The Mac is asked at most `kMaxAsks` = 2 times for a target size, within ±3 pt (`tol`). Its echo of our own
  request is recognised and ignored.
- A size the Mac did not take is never asked again on a timer. Only a new size from the user asks again.
- Then:
  - a maximized or snapped window shows the Mac window 1:1 in the middle (letterbox);
  - otherwise the Windows window takes the Mac's size once. That resize is marked as an echo, not a new user
    size.
- UI scale changes set `applying`, so they are never sent to the Mac. `WM_DPICHANGED` already ignored the
  suggested rectangle.

**Regression tests** (`tests/wsm_window_sync_tests.cpp`) use `FakeGuest` (clamps to 1920x1050, minimum 400x300,
8 pt steps, 150 ms latency) and `FakeWindows` (rounding at the DPI scale):

- maximize at 125 %: at most 2 asks, letterbox, no Windows resizes, and no asks over the next 30 s;
- restore to an odd size: the Mac rounds, Windows follows once, then it is stable for 20 s;
- a Mac that answers in 2 s: stable;
- a DPI change to 200 %: no asks and no resizes;
- the refusal loop: exactly 2 asks in 30 s.

Under the old timed expiry these tests fail with 8 checks, including `asks_late == 0`.

### 4a. Snap with an app that keeps its shape (iOS Simulator): letterbox, not stuck at the left

Windows Snap (Win+arrows, dragging to a screen edge, Snap Layouts, FancyZones) works on Mac app windows since
they have `WS_THICKFRAME` (a zero-width frame through `WM_NCCALCSIZE`; a maximized window is clamped to the work
area). An app with a fixed aspect ratio cannot take the tile's size. Snapped to the left half (1280x1392), iOS
Simulator answers `place 65: want 2560,31 1280x1392, got 2560,31 616x1391 via accessibility` and stays there.

**Cause.** The runtime reports a Mac window only when its frame changes, and the compositor ran
`reconcile_mac_report` only on those reports. The answer (616x1391) arrived well inside `windows_wins_ms`
(2.5 s), so the letterbox was not due yet, and no later report came to make it due. The picture stayed at the
left of the tile with the rest of the window transparent.

**Change.**

- A recheck timer on the compositor's control window (`kSizeRecheckTimer`, every 250 ms) calls
  `reconcile_mac_report` again with the Mac's last frame. It runs only while `sync::needs_recheck` says a window
  is still waiting: its size differs from the Mac's and it is not letterboxed yet, or it is letterboxed but no
  longer snapped/maximized. It is armed by every size Windows gives a window (`windows_sized`) and by every
  report that leaves a window waiting, and it stops itself when none is. It never runs for more than
  `kRecheckForMs` (10 s) after Windows last sized the window, nor for a window being dragged, fullscreen,
  minimized or a menu.
- Aspect lock, no 2.5 s wait. When the window is snapped or maximized and the Mac answered this Windows size
  with a frame that is short in one dimension only and matches the other within 3 pt (`one_side_short`), and
  has kept that frame for 300 ms (`mac_settle_ms`; the compositor tracks when the Mac window took its current
  size, `mac_size_ms`), it is letterboxed at once and that size is not asked for again. No size limit is
  learned from it: a "maximum width 616" would stop the user from widening the window after unsnapping.
  For the same reason the 2.5 s path learns no limits from a snapped window that is short in one dimension only.
- Letterbox drawing is unchanged: `frame_view` centres the picture 1:1 (`centered_placement`, shrunk only if it
  is bigger than the window), `layout` puts the black `background_visual` below it over the whole client area,
  and `map_point` maps the pointer through the same view, so a click on the black bars goes nowhere and a click
  on the picture lands at the right Mac point.
- Unsnap: Windows puts the old size back, which is asked of the Mac like any other size; the letterbox goes
  as soon as the sizes match (or, if they never do, when the Windows window follows the Mac after 2.5 s).

**Tests** (`wsm_window_sync_tests`): a `Compositor` model that only sees reports when the frame changes plus the
250 ms timer, against `AspectMac` (616/1391 shape, 1391 pt Mac screen):

- Win+Left to 1280x1392: one report (616x1391), letterboxed within 1 s, one ask, no Windows resize, no limits
  learned, timer stopped; unsnapping to 400x903 matches again and clears the letterbox;
- a Mac window that already had its final shape (no report at all): letterboxed by the timer after 2.5 s;
- the old compositor (reports only): never letterboxed, which is the bug;
- an ordinary app (TextEdit) snapped: takes the size, no letterbox;
- `one_side_short`, and pointer mapping through a letterboxed view at 100 % and 150 %.

## Files

Host:

- `src/wsm-compositor/include/wsm/window_resize.hpp` (new);
- `src/wsm-compositor/include/wsm/window_sync.hpp`;
- `src/wsm-compositor/include/wsm/compositor.hpp`;
- `src/wsm-compositor/src/compositor.cpp`;
- `src/wsm-runtime/include/wsm/window_streamer.hpp`;
- `src/wsm-runtime/src/window_streamer.cpp`;
- `src/wsm-runtime/include/wsm/winshot_client.hpp`;
- `src/wsm-runtime/src/winshot_client.cpp`;
- `src/wsm-runtime/include/wsm/winshot_protocol.hpp`;
- `src/wsm-runtime/include/wsm/guest_display.hpp` (new);
- `src/wsm-runtime/include/wsm/guest_display_api.hpp` (new);
- `src/wsm-runtime/src/runtime_host.cpp`;
- `src/wsm-runtime/src/wsmd.cpp`;
- `src/wsm-runtime/src/wsm_cli.cpp`;
- `src/wsm-manager-winui/Sections/DevicesSection.xaml` and `DevicesSection.xaml.cs`.

Guest:

- `src/wsm-guest-agent/wsm_winshot.m`;
- `src/wsm-guest-agent/build-all.sh`, which now links `-lcompression`.

`wsmg` rebuilds and reinstalls `~/bin/wsm_winshot` from these sources.

Tests:

- `tests/wsm_window_resize_tests.cpp` (new);
- `tests/wsm_guest_display_tests.cpp` (new);
- `tests/wsm_window_sync_tests.cpp`;
- `tests/wsm_winshot_protocol_tests.cpp`, with LZ4 tests;
- `tests/lz4_test_encoder.hpp` (new).

## How to verify on the PC

1. Rebuild the host (wsmd, wsm, Manager). In the guest, rebuild and reinstall the helper (`wsmg` update, or
   `build-all.sh` then reinstall `wsm_winshot`). Restart the helper agent. Its `HELLO` in
   `logs\window-stream.log` must say `v3 ... lz4`.
2. Take a baseline and compare. Run `set WSM_WINDOW_STATS=1` (or `wsm window-stats --watch` while wsmd runs),
   then drag a Safari window's right edge for 10 s. In `logs\window-stats.log` compare:
   - fps;
   - `MB/s (wire ...)`: wire should be several times lower than pixels;
   - `transfer` and `present`;
   - `resize-rt`;
   - `slowest`.

   Repeat with `WSM_LIVE_RESIZE=ax` and compare `resize-rt`. Repeat with `WSM_WINSHOT_LZ4=0` to see what
   compression buys.
3. Affordance. Hover each edge and corner of a Mac window: the Windows sizing cursors must appear within about
   6 px of the edge (more at a higher DPI). Dragging must resize, and the picture must follow the edge at once
   (scaled) and sharpen when the Mac catches up. Test Win+Up, the Snap Layouts flyout (hover the green button),
   and dragging the title bar to a screen edge.
4. Sharpness. Run `wsm guest-display`: on a 2560x1440 monitor at 100 % it must show `resolved 2560x1440`,
   `restart_required true`. Restart macOS. The Mac screen must then be 2560x1440 (`ssh wsm system_profiler
   SPDisplaysDataType`), and `wsm window-stats` frames must be presented without the native pass
   (`window_native_info` false: the scale is 1:1).
5. Feedback loop. Maximize a window whose app has a maximum size, or any window when the Mac screen is smaller
   than the monitor. It must letterbox and stay still. `logs\window-stream.log` must show at most two
   `place ...` lines for it, none later. Zoom with Windows Magnifier, change the display scale, and move the
   window to a monitor with another DPI: no `place` lines may appear.
6. Snap (section 4a). With TextEdit and with iOS Simulator, try Win+Left, Win+Right, Win+Up (maximize),
   Win+Down (restore), dragging the title bar to the left/right edge and to the top, the Snap Layouts flyout over
   the green button, and a FancyZones zone if PowerToys is installed. TextEdit must fill the tile. Simulator
   must be centred in the tile on black within about a second, take clicks at the right place, and show at
   most one `place` line per snap in `logs\window-stream.log`. Unsnapping (Win+Down, or dragging the window
   off the edge) must bring back the size it had before, without black bars.
7. Unit tests. Run `ctest -R "wsm_window_(resize|sync)|wsm_guest_display|wsm_winshot_protocol"`.

## 5. Measured on the live Mac: why it was 3-5 fps, and the capture backend (macOS 26.7, vGPU)

Measured with `wsm_winshot bench` (since removed), a standalone probe and `wsm window-stats` on the running VM (2190x1049 Safari window,
a test app animating and resizing its own window at 60 Hz):

| What | Cost |
| --- | --- |
| `CGWindowListCreateImage` call (idle window) | 10-25 ms. On macOS 26 it is a ScreenCaptureKit round trip (`SLSWindowListCreateImageProxying`). |
| Reading the pixels of that image (`CGDataProviderCopyData`) | **35-40 ms** at 2190x1049: more than the capture itself |
| Row diff (memcmp) | 4-6 ms |
| `SLSHWCaptureWindowList`, `CGDisplayCreateImage`, `SCScreenshotManager` | 20-100 ms: no better |
| `SCStream` frame delivery | 30-50 frames/s, pixels read in place from the IOSurface, ~15 % of one core |
| Another process capturing at the same time | blocks for 30 s, then fails (one capture client at a time) |

**Root cause.** The pump captured every subscribed window, one after the other, on every pass, whatever the window was
doing: 8-10 windows x 50-60 ms = 0.4-0.6 s per pass, so every window, the animated one included, got 2-4 fps. Resize
round trips looked slow for the same reason (capture time, not the ssh/bus transport).

**Change** (`wsm_winshot.m`; the `WSM_CAPTURE` modes and `--cg`/`--sck` switches that selected the old polled paths were removed afterwards):

- One persistent `SCStream` per window. Frames arrive when the window changed; the newest is kept as the retained
  IOSurface pixel buffer (latest wins, no copy), diffed in place against the last sent frame and sent as before
  (partial row band + LZ4). Frames the system marks as having no damage are dropped without touching the pixels.
- The serve loop sleeps in `select` on the socket and a wake pipe poked by the stream callbacks: nothing is polled.
- The stream configuration follows the window size from the frames themselves (content rect / content scale), with one
  update in flight and latest-wins. The first version asked the window server for every window's size on every pass,
  which took hundreds of ms when the server was busy.
- A window that did not change for 20 frames is sampled at 5 Hz (the system reports "damage" for static windows
  at ~20 frames/s, which kept WindowServer and replayd busy); two changed frames bring the full rate back.
- The system's dirty rectangles are only trusted for "nothing changed": as a row band they missed changes of animated
  layers (`WSM_CAPTURE_HINTS=1` turns the band back on).
- A window whose stream fails or stays silent for 12 s falls back to the legacy path (at most 4 captures a second).
- ScreenCaptureKit adds a 66x20 sharing-indicator chip window (sharing state 0, no title) to every app whose windows it
  streams. The guest never streams chips, and the window reporter in `window_streamer.cpp` skips them
  (needs the new `wsmd`; until then they show up as small windows).

**Results** (host-side `wsm window-stats`, same app, same Mac):

| Scenario | legacy | `auto` (SCStream) |
| --- | --- | --- |
| Window animating at 60 Hz, 900x632, 8 windows subscribed | 3.3 fps | 26-29 fps (cap: host interval 33 ms) |
| Window resizing at 60 Hz (the app itself manages 9-27 redraws/s: WindowServer is at 100 %) | 3.3 fps | 8-12 fps |
| Idle, all windows static | winshot 4 % CPU, WindowServer +0 | winshot <2 %, WindowServer +4 points |

Not possible here: PLACE (Accessibility is not granted to `wsm_winshot` in this VM: `ax=denied` in the HELLO line), so the
resize runs through the host's edge-drag fallback until it is granted; and the resize frame rate above 10-12 fps is limited by
the Mac itself (software compositing, WindowServer saturated), not by capture.

## 6. Live edge drag: what exists, the safety guard, and measurements (Dec 2026)

**What was asked.** Map a Windows edge drag to a real drag of the Mac window's edge (press at `WM_ENTERSIZEMOVE`,
move with the Windows edge, release at `WM_EXITSIZEMOVE`), so macOS resizes live and the app re-lays out every
frame, instead of Accessibility `PLACE` plus a stretched preview.

**Finding.** That mapping already exists and is the default: `WM_SIZING` -> `WindowStreamer::on_resize_drag`
presses the Mac's left button 1 pt inside the matching edge or corner (phase 0), moves the pointer with the
Windows edge (phase 1) and releases it (phase 2), then sets the exact final frame once with Accessibility when
`ax=granted`. `WSM_LIVE_RESIZE=ax` is the opt-in alternative (PLACE per step). Nothing in the default path was
rewritten, so there is no new on/off setting: the default stays the pointer drag, `WSM_LIVE_RESIZE=ax` selects the
Accessibility path and `WSM_RESIZE_PREVIEW=stretch|fill|none` still picks the picture shown while the Mac catches up.

**What was missing: the button was never guaranteed to be released.** If the Windows window vanished mid-drag (the
Mac app quit or closed it) or the size loop ended without phase 2, the Mac's left button stayed down. Added
`resize::DragGuard` (`window_resize.hpp`, unit tested) and `WindowStreamer::release_resize_drag`. It releases the
button, clears the drag state and logs `resize drag <id>: released the Mac button (<why>)` to
`logs\window-stream.log` when:

- the window is gone from the runtime's list (`window gone`);
- Windows' physical left button has been up for 400 ms with no drag step (`windows button already up`);
- the drag has lasted more than 120 s (`timeout`; holding still is never a timeout);
- keyboard focus leaves WSM (`focus lost`), or the streamer stops (`stop`).

The capture loop ticks the watchdog; the normal phase 2 release is unchanged.

**Measured** (live Mac, macOS 26.7, TextEdit, drags with `mouse_event` at 20-40 ms per step; `wsm window-stats`):

| Case | Pointer drag (default) | `WSM_LIVE_RESIZE=ax` |
| --- | --- | --- |
| 880x448 window, +300 px, 2 s drag | 10-18 fps while dragging, resize round trip 115-155 ms | not measured |
| 1475x738 window, +/-250 px, 1.5 s drag (old and new build) | 2-5 fps, round trip 210-440 ms | 2-4.6 fps, round trip 300-540 ms |
| Final size, 14 edge/corner/small/large/fast/slow drags | Windows size == Mac size in all 14 (the Mac's screen width caps a grow) | one case ended 20 px off the Windows size |

The frame rate and round trip are set by the Mac (software compositing, WindowServer busy), as in section 5: a
bigger window drags slower. Both paths are bounded by the same capture rate, so the pointer drag is not slower than
Accessibility and needs no permission; it sends one ask per pointer step (about 50 per drag against 11-16 for AX).
The stretched picture only shows for about one round trip (115-450 ms behind the pointer).

**Checks.** All 4 edges and 4 corners, shrink and grow, fast (12 steps, 180 ms) and slow (40 steps, 1.6 s): the Mac
button state (`CGEventSourceButtonState`) was up after every drag. Killing the Mac app during a drag released the
button through the guard (`window gone`).

**Known problems.** The stretch is not removed: it only lasts until the Mac's next frame, and that is
115-450 ms. `fill` would show no stretched content but was not compared visually. Dragging a top or left edge moves
the Mac window's origin while the Windows window stays under the pointer; the final Accessibility placement and the
window offsets re-anchor them, so Mac coordinates are not the Windows coordinates. Moving the pointer over the Mac's
own desktop is visible to the guest during a drag (the Mac cursor follows the edge).

**Canvas re-measurement (Dec 2026).** Same kind of drags, window on the canvas display (see window-mode-path.md, Outcome): Windows size == Mac size in 6/6,
resize round trip median 328 ms (frames 5-11 fps while dragging, all of it the Mac), no capture or transfer stage at all.
