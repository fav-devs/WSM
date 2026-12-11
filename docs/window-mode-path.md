# Window mode: one path (design investigation, 2026-12-11)

Status: investigation only. Nothing was built, deployed or restarted. Written from the repo docs and code, plus
read-only probes on the live Mac (macOS 26.7.3).

Tags used below: **[code]** read in the repo, **[doc]** measured in an earlier doc in this repo, **[probe]** checked
today on the live Mac, **[memory]** my belief about macOS, not verified here.

## Where we really are

- Window mode today = one `SCStream` per window (`wsm_winshot`, backend `sckstream`), diffed, LZ4, over **ssh**
  (`via=ssh` in `logs\window-stream.log`: the bus transport is built but not what runs) [code, probe of log].
- Measured limits [doc: window-mode-resize.md s5, window-texture-export-feasibility.md s8]:
  - animating window: 26-29 fps best case; 6-11 fps delivered in the loaded run;
  - resizing: 8-12 fps (the Mac itself: software compositing, WindowServer saturated);
  - an SCK stream doubles WindowServer CPU (about 85 % with SCK, about 40 % when the same window is cropped from
    the display framebuffer) and costs the animation a quarter of its frame rate;
  - the same window cropped from VNC: 15-21 fps delivered. Transport (ssh vs bus) was never the limit.
- The cheap fix that the docs recommend is already built but **never run**: the canvas display (second Reims
  display, windows placed side by side, cropped on the host). `canvas-display.json` is `mode: off`; vm.toml has no
  `head=1`; the helper already says `canvas=1` and `ax=granted` in HELLO [probe of log + config].
- So the repo has had 4 capture ideas built (legacy crop, SCK, bus, canvas) and the decisive 30-minute measurement
  (canvas with VNC head 1) has not been done. That is the "no path" feeling: we keep building before measuring.

---

## Q1. One Space per window, capture/scale the whole Space?

**Verdict: no.** The useful half of the idea (a surface where windows never overlap, so no scanning/masking) is
already built as the canvas display, and it does not need Spaces.

### How would a window get alone on a Space?

| Way | Works on macOS 26 with SIP on? |
| --- | --- |
| Mission Control "+" / drag window to a Space | Manual only; no public API. |
| Private SkyLight: create a managed Space, move a window into it (`SLSSpaceCreate`, `SLSMoveWindowsToManagedSpace`, `SLSSpaceSetCompatID`...) | [memory] These calls are only honoured for a caller with Dock's connection rights. That is why yabai needs its Dock scripting addition, which needs SIP partly off, and Apple tightened it again in Sonoma 14.5. SIP is **enabled** here [probe: `csrutil status`], and `docs/architecture.md` treats SIP-off as out of bounds. `SLSSpaceCreate` made by an ordinary client yields a private (level) Space, not a user Space. |
| Full-screen Space: set `AXFullScreen` on the window | Works with Accessibility only, no SIP change. [doc: step-b s2] confirms: the window becomes a Space of its own filling the display exactly, the menu bar hides, and every other window on that display disappears. `wsm_winshot` already has `FULLSCREEN <wid> 0|1`. |

So the only realistic way is the full-screen Space, and that decides the rest.

### What it would cost, honestly

1. **The Space is as big as the display, not the window.** The display mode is per display and fixed at VM start
   (`reims-graphics-pci.resolution`; no HiDPI modes; changing it live stretches the framebuffer) [doc]. A window in
   its own full-screen Space is resized by the app to the whole display. That is the opposite of window mode: the
   app lays out for 2560x1440, and we would then have to scale/crop it down again. This does not remove the
   scaling problem, it creates a new one (apps with a different layout, min/max sizes, Tahoe full-screen chrome).
2. **One visible Space per display at a time.** WindowServer only composites the visible Space. The framebuffer (VNC /
   screendump) holds only that Space. Concurrent windows need concurrent visible Spaces: the Reims device has at most
   4 displays, 3 of them hot-pluggable [doc], so at most 4 windows at once, each with a full-display read-back
   (14.75 MB/frame at 2560x1440). Window mode with 8-10 windows (the case in the docs) is impossible.
3. **Capturing a non-visible Space's window** (to avoid the cap): SCK/SLSHWCapture of a window on a hidden Space is
   [memory] unreliable (stale or blank; SCK's default is on-screen windows). **Cannot be determined without a test**,
   and it would put us back on per-window SCK, i.e. on the 85 % WindowServer problem we are trying to leave.
4. **Switching**: Space switch animation (300-500 ms, can be shortened by Reduce Motion but not removed), keyboard
   focus and menu bar follow the active Space, and Mission Control / Dock behaviour is untested [doc]. Windows that
   leave full-screen come back a few points different (Terminal: 5 pt) [doc].
5. **SIP/entitlements**: the full-screen route needs only the Accessibility grant that `wsm_winshot` already has. The
   private-Space route needs SIP changes: no.

### Does it remove scanning/scaling?

- Occlusion/"scanning": removed, but the canvas display removes it as well and cheaper: windows side by side on a
  hidden second display, one framebuffer read, no Space switching, 3 (display) + unlimited windows.
- Scaling: not removed (see 1). The Windows side already shows the frame 1:1 when Mac pixels == Windows pixels
  (`guest-display auto`, 100 % scaling) [doc].

Keep from the idea: nothing new. Do **not** build it.

---

## Q2. Why SCK, and is it the best capture here?

Honest answer: SCK is there because it is the only option that gives the pixels of an occluded window cheaply
without reading the display, and it was the first thing that worked. It is the worst choice for the VM's real
bottleneck (a saturated guest WindowServer), and it is the source of the traffic-light problem (the sharing chip).

| Option | Performance in this VM | Resize | Covered / minimised | TCC friction | Verdict |
| --- | --- | --- | --- | --- | --- |
| **SCStream per window** (now) | 26-29 fps animating, 8-12 resizing [doc]. +45 points WindowServer CPU, replayd 11-14 % [doc]. One capture client at a time (a second one blocks 30 s) [doc]. | Stream config follows window size; fine. | Covered: correct pixels. Minimised: no frames [memory, untested]. | Screen Recording, granted once in System Settings; only for Aqua LaunchAgent processes, not ssh [doc]. Draws a 66x20 sharing chip over the traffic lights [doc, code]. | Keep only as a fallback. |
| `CGWindowListCreateImage` | On macOS 26 it is a SCK round trip: 10-25 ms plus 35-40 ms to read pixels [doc]. Obsoleted in the SDK; resolved with `dlsym` [doc]. | Fine, but polling. | Same as SCK. | Same TCC. | No. Slower than SCStream, same cost to WindowServer. |
| Private `SLSHWCaptureWindowList` / `CGSHWCaptureWindowList` | 20-100 ms [doc]; no chip. Same WindowServer render. | Polling. | Covered OK. | Same TCC, private API, breaks across releases. | No. Only useful for a one-shot (traffic-light reference), which we should stop needing. |
| `CGDisplayCreateImage`, `SCScreenshotManager` | 20-100 ms [doc]. | - | - | Same TCC. | No. |
| **Display framebuffer from QEMU (VNC / screendump), crop on the host** | Zero guest work. 15-21 fps delivered for a 2 Mpx animation, WindowServer back to about 40 % [doc]. The display viewer alone reached about 23 fps [doc]. | Crop follows the window rect; rect may lag a frame (risk, unmeasured). | **Occlusion**: pixels of a covered window belong to the top window; this is why SCK was added. Minimised: not on screen, nothing to show (nothing to show anyway). | **None** (no guest permission, no helper). Works in the VM by construction. | **Best base**, if occlusion is solved. |
| **Canvas display** (hidden Reims head 1, windows side by side) = framebuffer crop without occlusion | Same pixel cost as the framebuffer path; guest cost of display 1 equals display 0 [doc]. Needs VNC on head 1 (VM start argument) to beat screendump (about 10 fps) [doc]. | Window size clamped to canvas (2560x1409 usable). Resize works as before (AX/pointer). | Occlusion gone by construction. Full-screen windows, sheets/menus, too-big windows stay on the old path. Minimised windows leave the canvas listing. | Accessibility for placement (already granted). No screen-recording on the hot path. | **The path.** Built (`canvas_display.cpp`), unverified. |
| CGVirtualDisplay per window / per group | The private classes exist [doc], but a virtual display has no host-readable framebuffer: the guest would need a capture again. | - | - | - | No. Reims heads do the same thing with a host-readable framebuffer. |
| Export textures from the vGPU / inject into WindowServer | [doc] months, high risk, breaks per release, SIP. | - | - | - | No. Already rejected in `window-texture-export-feasibility.md`. |

Unknowns that only a live test settles:
- VNC head 1 frame rate (the whole decision rests on it) [doc: "Go/no-go for the canvas rests on this number"].
- Whether the host crop stays aligned with the window rect during a resize drag.
- Whether the Mac's own software compositing (WindowServer saturated at 2560x1440) caps resize at 10-12 fps whatever
  the capture. [doc] says yes for resize, so expect resize to stay 10-20 fps and say so.

---

## Q3. Traffic lights

### What happens today [code]

- The Windows window is a borderless `WS_POPUP`; the Mac title bar is part of the captured picture
  (`compositor.cpp` ~1624). There is no Windows-drawn chrome.
- `WindowStreamer::hit_caption` (`window_streamer.cpp` ~2685-2706) finds the yellow and green buttons by **colour
  scanning** of the frame's top-left 110x56 px (~2118-2135; thresholds on saturated yellow/green) and returns
  `HTMINBUTTON` / `HTMAXBUTTON` near them. Red is not intercepted: the click goes to the Mac as a real mouse click at
  that point.
- Windows side: `HTMINBUTTON` -> `ShowWindow(SW_MINIMIZE)` (the Mac window is **not** minimised, so Mac and Windows
  disagree); `HTMAXBUTTON` -> `toggle_fullscreen` (host fullscreen, not the Mac's zoom); `HTCLOSE` is swallowed
  (`compositor.cpp` 1233-1235, 1284).
- Hover glyphs (x, -, +) only appear on the Mac side when the guest pointer is over the lights. The SCK chip covers
  them, so `wsm_winshot` patches the chip region with a reference taken before the stream started and re-takes that
  reference with one-shot SCK captures at about 14 Hz while the pointer is in the corner (`maintainChip`,
  `refreshHoverPatch`, `fillPatch`, `wsm_winshot.m` ~546-632).

### Why it looks/behaves wrong (inferred from the code, not tested)

1. Inactive windows draw grey lights; the colour scan finds nothing, so `min_x/zoom_x` stay stale or 0 and the
   hit-test is wrong for unfocused windows.
2. Yellow and green do something other than what the pixel shows (min = Windows-only; green = host fullscreen).
3. Red/hover rely on a real Mac click at a spot the picture suggests, with the chip and a 14 Hz one-shot hack in
   between. The hover state lags and flickers by design.
4. macOS 26 lights are larger and positioned differently than the hard-coded 90x44 / 80 px / 81 px^2 assumptions
   (`window_streamer.cpp` 2573, 2703, 2706). Not verified; read the real geometry from AX.

### Options

| Option | Verdict |
| --- | --- |
| Hide the Mac chrome and draw a Windows title bar above the window | No. The Mac "title bar" is the app's toolbar in Safari, Finder, Notes, Mail (unified toolbars), so it cannot be cropped without cutting content, and AX cannot hide it. It would also double the chrome. |
| Capture the chrome and let the user click it (today) | Source of all four problems above. |
| **Keep the Mac title-bar pixels, host draws the three lights on top and acts through AX** | **Yes.** |

### Minimum to make it feel right

1. Guest (`wsm_winshot`, built/shipped via `wsmg` only): AX gives the three buttons per window.
   - New command `WINBTN <wid> close|min|zoom` -> `AXPress` on `AXCloseButton` / `AXMinimizeButton` /
     `AXZoomButton` of the window found by `_AXUIElementGetWindow` (same pattern as `PLACE`/`WINSTATE`;
     runs on the existing serial AX queue).
   - Report the buttons' frames (AX position/size) and the window's active state in `WINSTATE` (or a new
     `CHROME` line), refreshed on resize and focus change. This replaces the colour scan.
2. Host: draw the lights (circle + glyph on hover, grey when the Mac window is not frontmost) in the compositor
   over those rects; hit-test them from the AX rects. Hover is local to Windows: no guest round trip, no chip
   reference, no 14 Hz one-shot captures.
3. Actions: red -> `WINBTN close` (works unfocused, no pointer synthesis, no focus steal). Yellow -> `WINBTN min`
   **and** `SW_MINIMIZE` (restore from the taskbar sets `AXMinimized` false). Green -> keep the Windows maximize
   with the Snap Layouts flyout (already works with letterbox, `window-mode-resize.md` s4); do not map it to Mac zoom.
4. Keep double-click on the title bar = Windows maximize (already) and drag = move (already).

Unknown without a test: macOS 26 button geometry and whether `AXPress` on the zoom/min buttons behaves for all apps
(Electron and Catalyst windows sometimes lack AX buttons; fall back to a pointer click at the AX rect).

---

## Q4. The one path (6 steps)

Principle: stop building capture paths. Do the cheap user-visible fix, take **one** measurement, pick the winner,
delete the loser.

| # | Step | Done when (measurable) |
| --- | --- | --- |
| 1 | **Traffic lights via AX** (Q3). Needs no VM restart: guest helper rebuild through `wsmg` and a host build. | On Safari, TextEdit, Terminal, an Electron app: red closes the window, yellow minimises both Windows and Mac windows and the taskbar restore brings both back, hover glyphs show within 1 frame of hover, an unfocused window's lights are grey and still clickable. 0 `refreshHoverPatch` one-shot captures in a 60 s hover test (log counter). |
| 2 | **Canvas go/no-go measurement** (the 30-minute test the docs ask for). Needs one Mac restart: owner agrees first. Set `[windows] canvas = "auto"`, restart, confirm `vnc_head1: true` and `source.kind = "vnc"`. | With the 2000x1000 `anim` window and 5 windows open: `wsm window-stats` delivered fps >= 20 for the animated window (SCK baseline 6-11), guest WindowServer CPU <= 50 % (baseline 85 %), 5 windows placed without overlap, crops exact (no 1 px shift). **Gate:** if fps < 15 or placement is flaky, go to step 2b. |
| 2b | Fallback if the gate fails: hybrid "clean window = crop from head 0, else SCK" (Step A in the feasibility doc). Needs no restart. | Same numbers as step 2 for a frontmost, unobstructed window. |
| 3 | **Make the winner the default capture path**; SCK only for what cannot use it (full-screen, too large for the canvas, sheets/menus, canvas degraded). | Fresh window mode start with defaults: windows on the canvas appear with no `winshot: ... sckstream` subscription for them; WindowServer idle CPU with 5 static windows <= 10 points above no-window-mode. |
| 4 | **Cleanup of what the decision makes obsolete** (see list below). | Repo builds, tests pass (`ctest`), lines removed counted in the commit message. |
| 5 | **Resize feel on the canvas**: keep the pointer-drag path (works without AX, no new code); measure only. | Edge-drag a canvas window 10 s: final Windows size == Mac size in 14/14 drags (as in `window-mode-resize.md` s6); resize round trip <= 300 ms median; stretched preview visible <= 1 round trip. |
| 6 | **Then, and only then, switch transport to the bus** (`via=bus`) and have the helper write straight into the ring. | `window-stats` shows `via=bus`; transfer stage drops against `WSM_WINSHOT_BUS=0` on the same drag test. If the transfer stage is < 10 % of frame time, drop the step. |

### Delete or stop doing

- **Stop**: the Spaces idea; any new capture backend; texture export; more per-window SCK tuning (idle throttles,
  hint bands, chip search). Each of these tunes a path step 3 demotes to fallback.
- **Delete after step 3** (if the canvas wins): the chip-patch machinery (`maintainChip`, `refreshHoverPatch`,
  `fillPatch`, `pre_px`, `WSM_NO_CHIP_PATCH` / `WSM_NO_HOVER_PATCH`) once step 1 draws the lights on the host (the
  chip then only covers 66x20 px of a fallback window and can be cropped out or accepted); the colour scan in
  `capture_loop` (`window_streamer.cpp` ~2118) and the `min_x/zoom_x` fields; `capture backends legacy/sck/--cg`
  (`WSM_CAPTURE` modes), and the `hwprobe`/`scprobe`/`bench` developer commands once the numbers are in this doc.
- **Delete after step 2 if canvas wins**: the separate "second Mac display" feature (`second_display.hpp`,
  `second-display.md`), which shares head 1 with the canvas and was never finished (no second reader/window).
- **Freeze, not delete**: the bus window channel (works, tested on Linux only, not the bottleneck); `WSM_LIVE_RESIZE=ax`.
- **If canvas loses (fps < 15 even on VNC)**: delete the canvas controller, keep step 2b, and say clearly that
  resize/animation are capped by the Mac's software compositing (about 10-20 fps) and not by capture.

### What I could not determine without testing on the live Mac

- VNC head 1 fps (decides step 2; needs a VM restart, which I was told not to do).
- Whether a window on a non-visible Space can be captured at all (only matters for the rejected Spaces idea).
- Whether `SLSMoveWindowsToManagedSpace` and friends still work unprivileged on 26.7.3 (my belief: no). I tried to
  check symbols with `nm` on SkyLight, but on macOS 26 the library lives in the dyld shared cache, so the 0 hits are
  meaningless. Not worth pursuing given the verdict.
- Real macOS 26 traffic-light geometry and AX behaviour of the three buttons per app (step 1 reads it from AX).
- Whether the Windows crop stays aligned with the Mac window rect during a fast resize (step 5).
- Whether SCK delivers frames for a minimised window (assumed no).

---

## Outcome (2026-12-11, same day)

- **Q1 Spaces:** rejected, as above. Not built.
- **Canvas display:** measured on the live Mac: 25.9 fps for an animated Terminal (about 954x724) with the guest WindowServer at 13-18 %,
  against 6-11 fps and about 85 % with per-window SCK. Now the default (`auto`); SCK stays as the fallback (`ea3ffdce`).
- **Traffic lights (step 1):** AX-driven, host-drawn (`bcaa89b1`). Verified on the Mac: `CHROME` geometry, `WINBTN` min/restore/close. The host
  drawing renders cleanly in Safari; click behaviour on Windows (hover glyphs, grey unfocused lights, taskbar restore) is still to be exercised by hand.
- **One Mac program:** all TCC-holding helpers are modes of `wsm-agent` (`036dec69`), so permissions are granted once for `/Users/wsm/bin/wsm-agent`.
- **Still to do from the plan:** steps 4 (delete the obsolete capture code) and 5/6 (resize measurement, bus transport).
- **Step 4 (cleanup), done.** Removed: the separate "second Mac display" feature (`second_display.hpp`, `docs/second-display.md`,
  `GET|POST /api/settings/second-display`, `vm.display.second` in wsm.toml and its schema, the Manager's Devices-page card, mock-wsmd route,
  tests); in `wsm_winshot.m` the `bench`/`hwprobe`/`scprobe` probes, the `WSM_CAPTURE` modes and `--cg`/`--sck`/`--sckstream` switches, the
  `BACKEND` command (the host never sent it) and the hover-glyph refresh (`refreshHoverPatch`, `WSM_NO_HOVER_PATCH`: the host draws the
  lights and their glyphs). The colour scan and `min_x/zoom_x` were already gone with step 1.
  **Kept, with reasons:** the SCStream backend and its per-window `CGWindowListCreateImage` fallback (a stream that fails or stays silent
  needs something; fallback windows and old hosts still use it); the static chip patch (`maintainChip`, `fillPatch`, `pre_px`,
  `WSM_NO_CHIP_PATCH`): a fallback window streamed by SCK still has the 66x20 sharing chip over its title bar, and the host-drawn
  discs do not cover it; `png [--sck]` (one-shot diagnostic); `WSM_CAPTURE_HINTS`, `WSM_SCK_*` tuning knobs (small, still meaningful).
- **Step 5 (resize feel on the canvas), measured 2026-12-11** with real mouse input (`mouse_event`, 15-40 ms steps, 8-10 s oscillating drags of a Terminal
  window's bottom-right corner, right edge and bottom edge, amplitude 200-350 px) and `GET /api/window-stats`:
  - final Windows size == Mac size in **6/6** drags on the canvas and 5/5 on the SCK fallback (sizes read back from the Mac with `winshot list`);
  - resize round trip on the canvas: median of per-second averages **328 ms** (mean 387, worst per-second p95 1.3 s), 89 samples; on the SCK
    fallback 368 ms. That is above the 300 ms target and bounded by the Mac (frames 5-11 fps while dragging: software compositing,
    VNC head 1), not by anything on the host; transfer/capture/queue are 0 ms on the canvas, prepare 0.4 ms, present 1.0 ms;
  - the host crop stayed aligned during a fast drag (15 ms steps, 4 cycles): screenshots every 0.8 s show the stretched preview filling exactly the
    window rect with no strip of the neighbouring pixels, and a crisp, exact picture after release.
  - **Defect found and fixed:** with Safari (1920x965) plus three other windows the canvas was full; Safari, which macOS had opened on the canvas
    display, had no slot and stayed there, covering the placed windows. All of them then counted as "not clean" and fell back to SCK, so the
    first drag series ran on the fallback. `Planner::plan` now sends a window that has no slot and sits on the canvas display to display 0
    (tested by `test_planner_full_canvas`); after the fix all placed windows are clean and cropped.
- **Step 6 (bus transport): dropped.** On the same drag test the transfer stage of a window on the SCK path with `via=ssh` is **1.5 ms** per frame
  against 128 ms capture (about 1 % of frame time; the drag frames arrive every 100-500 ms), and 0 ms for windows on the canvas, which are cropped
  on the host and never cross the tunnel. The threshold was 10 %; switching to `via=bus` could save at most 1 %. The bus window channel stays frozen,
  and `via=ssh` stays the default.
