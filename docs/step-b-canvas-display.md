# Step B: the hidden "canvas" display, live probe and design

Status: measured on the owner's PC and the running Mac (macOS 26.7.3, QEMU 11.1, reims-graphics-pci with `displays=4,connected=1`),
2026-12-10. Follows `docs/window-texture-export-feasibility.md` (section 8 "Measured"). Display 1 was hot-plugged for the probes and
unplugged at the end; `vm.toml`, RAM, balloon and the install dir were not touched; nothing was deployed.

> Implementation (code only, off by default, not verified live): [canvas-display.md](canvas-display.md). It follows section 7 with these
> differences: its own settings file `canvas-display.json` and `[windows] canvas` in wsm.toml instead of reusing `second-display.json`; the
> frame source is an interface with a VNC-head-N and a screendump-head-N implementation chosen by setting or automatically; windows wholly on
> display 1 that WSM did not place (menus, sheets) are cropped from the canvas too.

## Verdict

**GO for a prototype of Step B, with one measurement that must come first** (VNC on head 1, see "Blocking unknowns").

What works today, with no new driver or QEMU work:

* Display 1 plugs in at run time (one QMP property write), macOS adds it as a second 2560x1440 display at `(2560,0)`, right of display 0.
* Display 1's frame is readable on the host: QMP `screendump` with `head=1` gave the whole canvas (11 MB PPM, 45-100 ms per dump).
* Ordinary windows (Safari, Terminal, System Settings, Finder, an Electron app, an Open panel) move onto display 1 through the
  Accessibility API at chosen coordinates, read back exactly, stay there, and draw at full speed while nobody looks at that display.
* Placed side by side they do not overlap, so a crop of the canvas framebuffer equals the window, with no occlusion logic.
* The window reporter (`CGWindowListCopyWindowInfo`) already reports global desktop coordinates that include display 1.
* Host mouse clicks reach a window on display 1 (confirmed with a logging test window), but only with a guest-side pointer warp
  (section 4). That is a small guest command, not a blocker.

What is not proven and could change the decision:

1. **Frame rate of the canvas on the host.** VNC cannot be added to a running QEMU, so head 1 has no VNC listener on the live VM
   (`-vnc ...,head=1` is a start argument). `screendump` of head 1 delivers at most about 10-12 frames a second (7-8 with file reading
   and hashing in the loop). Step A's crop path measured 15-21 fps for the same animation, so **on screendumps alone B is not faster
   than A**. B pays off only if a VNC head-1 reader reaches the 20+ fps that head 0's reader showed. That needs one VM restart with
   `-vnc 127.0.0.1:16,display=gfx,head=1` and a 30-minute measurement. Everything else can be built and tested before it.
2. **Canvas size.** Display 1 offered only modes up to `resolution=` of the device, 2560x1440 here (all six modes are 1x). Larger needs
   a per-display `resolution=` list at VM start (untested syntax, see below). macOS clamps every window to the display's visible area
   (2560x1409 here), so a Windows window larger than the canvas cannot be shown exactly.
3. Sheets, menus and popups of canvas windows, Mission Control and Dock behaviour on display 1 were not verified (details below).

Gain compared with Step A (hybrid crop, only "clean" windows): B makes every window clean by construction, so the SCK path
(`wsm_winshot` streams: WindowServer 85% CPU and a 6-11 fps delivery in section 8) is needed only for fallbacks. The guest cost of
display 1 itself equals display 0: an animated 2000x1000 window cost WindowServer 57-72% and ran at 40-55 fps on either display
(section 3). Cost: two to three weeks and a more complex placement layer (section 7).

## 1. Hot-plugging display 1

**Facts.** The running QEMU command line contains `-device reims-graphics-pci,id=gfx,...,displays=4,connected=1` and
`-global reims-graphics-pci.resolution=2560x1440`, `-display none`, `REIMS_VGPU_WINDOW=0`. Display 0 is always connected; displays 1-3
are the bits 1-3 of the device's `connected` property (RV `design.md:4400-4560`, "Multiple displays").

The sockets `wsm-in.sock`, `wsm-cap.sock`, `wsm-ctl.sock` are held by wsmd (QEMU serves one client per `-qmp` socket). I used reims-ctl's own
socket and the `reims-ctl` CLI, which wsmd's install carries:

```
set REIMS_CTL_CONFIG_DIR=C:\Users\itztr\AppData\Local\Programs\WSM\runtime\config\reims-ctl
C:\Users\itztr\AppData\Local\Programs\WSM\cache\cargo\bin\reims-ctl.exe displays wsm-default                 # state, no change
C:\Users\itztr\AppData\Local\Programs\WSM\cache\cargo\bin\reims-ctl.exe displays wsm-default --connect 1    # plug (took 141 ms to return)
C:\Users\itztr\AppData\Local\Programs\WSM\cache\cargo\bin\reims-ctl.exe displays wsm-default --disconnect 1 # unplug
```

(`REIMS_CTL_CONFIG_DIR` is what `wsmd.cpp:637` sets for an isolated install; without it `reims-ctl` says "no VM named wsm-default".)

What it does over QMP (`reims-ctl/src/runtime.rs:222`), reproduced for wsmd, which should do the same on `wsm-ctl.sock`:

```json
{"execute":"qom-get","arguments":{"path":"/machine/peripheral/gfx","property":"connected"}}          -> mask, 1 now
{"execute":"qom-get","arguments":{"path":"/machine/peripheral/gfx","property":"display-changes"}}   -> must be true before a plug
{"execute":"qom-set","arguments":{"path":"/machine/peripheral/gfx","property":"connected","value":3}} -> plug display 1 (mask | 2)
```

`display-changes` is true once macOS's driver took the feature; before that a plug is refused. Keep the other bits when writing.

**Result in macOS** (`system_profiler`, CoreGraphics, NSScreen after the plug):

| Item | Value |
| --- | --- |
| Display count | 2, both "Reims Display", Connection Type Internal ("Built-in"), display ids 836014528 (main) and 836014529 |
| Mode of display 1 | 2560x1440, 1x (pixels = points), `NSScreen.backingScaleFactor` 1.0, same as display 0 |
| Modes offered on display 1 | 2560x1440, 2240x1260, 2000x1124, 1920x1080, 1696x954, 1280x720; **no HiDPI modes** (checked with `kCGDisplayShowDuplicateLowResolutionModes`) |
| Arrangement | macOS put display 1 at CG `(2560,0)` 2560x1440: right of display 0, top-aligned. NSScreen frames: `(0,0)` and `(2560,0)` |
| Menu bar | one per display: display 1 shows the active app's menu bar (31 pt, `visibleFrame` 2560x1409). Windows cannot sit above y=31 (AX position clamps to 31) |
| Spaces | `NSScreen.screensHaveSeparateSpaces` = true: each display has its own Spaces |
| Wallpaper | display 1 is the same dark flat colour as display 0 (no wallpaper image) |
| Dock | `autohide=1`; not seen on display 1 after pushing the pointer to its bottom edge for 2.5 s (not conclusive) |
| Mission Control | not tested |

**The freeze.** Display 0 stops presenting for the whole plug and unplug reconfiguration. Measured with an animated window and
a VNC client on head 0 (`rfbgap.py`: largest gap between framebuffer updates) and the window's own per-second draw counter:

* plug: one gap of **1.94 s** in VNC updates; the guest's animation dropped for 1-2 s (RV measured 1.1-1.2 s of display 0 frames;
  our number includes VNC latency and a loaded guest);
* unplug: one gap of **2.09 s**, animation dips to 10 draws/s for 1-2 s.

Do it once at the start and once at the end of window mode, never per window. WSM snapshots need the Mac shut down
(`docs/snapshots.md`; a RAM snapshot is already blocked by the GPU device), so RV's "device snapshot refused while display 1 is plugged"
does not add a restriction.

**Unplug behaviour.** A window left on display 1 when it was unplugged returned to its last display-0 frame (a test window that had been
placed from `(100,908)` was back at `(100,908)`), not to a tidy position. Plan on putting windows back deliberately.

**Mode change on a live display 1.** `CGConfigureDisplayWithDisplayMode` to 1920x1080 worked (display 1 bounds became 1920x1080) and macOS
shuffled every window on it. The QEMU console and the `screendump` stayed 2560x1440 and showed the 1920x1080 picture **stretched to
fill 2560x1440**, so a smaller mode makes the crop coordinates wrong. Setting 2560x1440 again restored the windows to their old
places. Rule: never change the canvas mode while window mode runs; choose its size at VM start.

## 2. Moving windows to display 1 with Accessibility

AX is available to ssh-started processes (`AXIsProcessTrusted()` = 1 from the ssh session: System Settings lists `sshd-keygen-wrapper`
as granted) and to `wsm_winshot` (`ax=granted`). I used both: a throwaway AX tool over ssh, and `wsm_winshot serve --port 4446` as a second
LaunchAgent (the production one on 4445 is held by wsmd) to test `PLACE`.

| Test | Result |
| --- | --- |
| `PLACE wid x y w h` to x >= 2560 for Terminal (46), Safari (64), System Settings (17), T3 Code (52), a test window | All moved; replies `PLACED` with the real frame; read-back equals the request except app limits below |
| App limits | Terminal snaps to character cells (800x500 became 800x499, later 954x724 became 954x719); System Settings is fixed at 723 wide; Finder minimum height 252. Read back the `PLACED` frame and use it |
| Window larger than the display | Clamped: asking 3000x1500 gave 2560x1409. Max size = display visible area |
| y < 31 | Clamped to 31 (menu bar). y > bottom: clamped so about 52 pt stay visible (1600 became 1388); x beyond the right edge clamped to leave about 40 pt (5200 became 5080) |
| Straddling `x=2000` (display 0 and 1) | Allowed. A window may span displays, so the layout must keep canvas windows wholly inside |
| Many windows side by side | Five windows plus an Open panel, no overlap, all drawing. Shadows visible in the framebuffer around each window |
| Keep them there | Windows stay where placed. They are not moved by macOS unless the display changes mode or disappears |
| New window of an app that already has a window on display 1 | Opens on display 1, cascaded (+29,+29) from that app's window: a Terminal's second window overlapped the first |
| New window of an app with none on display 1 | Finder window and a TextEdit Open panel opened on **display 0**; apps that restore their saved frame (Calculator) came back where they were. A macOS permission prompt ("sshd-keygen-wrapper wants access") appeared centered on display 0 |
| Fullscreen (`AXFullScreen=true`) | The window became a Space of its own filling display 1 exactly (`2560,0 2560x1440`), the menu bar hid, and **every other window on display 1 disappeared from that display** (separate Spaces). It must not be allowed on the canvas; leaving fullscreen (`AXFullScreen=false`) returned it, but Terminal came back 5 pt different in height |
| Minimize (`AXMinimized=true`) | The window left `CGWindowList` on-screen listing; the AX windows list became unreliable (the minimized window and sometimes others vanish from `AXWindows` for a moment). Restoring returned it to its place |
| Sheets and dialogs | The Open panel is an ordinary top-level window and was moved like any other. A true document sheet could not be produced (synthetic Cmd-S was not delivered); unverified |
| `AXWindows` ordering | Index positions change (a small 66x20 "window" appears and disappears). Always match by `CGWindowID` (`_AXUIElementGetWindow`), as `PLACE` does, never by index |
| PLACE latency | 33 ms to 1.3 s for ten consecutive PLACEs while two animations were running (median about 130 ms). Plan for 100-300 ms and a long tail under load |
| The 66x20 "chip" windows | The purple pill on each window is ScreenCaptureKit's sharing chip. The reporter already filters it (`window_streamer.cpp`, sharing state 0 and size <= 80x24). With no SCK stream on a window the chip does not exist, so it will not appear in a canvas crop; windows still on the SCK fallback keep it |

Conclusion for (2): the helper can place and keep ordinary windows on the canvas. It must also handle: fullscreen (refuse, leave on display 0,
or exit fullscreen), windows that open on display 0 (move within about 100-300 ms of first sight), size refusals, and minimized windows.

## 3. Pixels on the host, rates, and macOS behaviour

**Reading head 1.** `screendump` takes `head`; the existing code hard-codes `"head":0` in `QmpUnixClient::capture_screendump_ppm`
(`qmp_unix.cpp:203`). This worked on the live VM:

```json
{"execute":"screendump","arguments":{"filename":"C:/.../h1.ppm","device":"gfx","head":1,"format":"ppm"}}
```

Result: a 2560x1440 PPM (11,059,217 bytes) of display 1, menu bar included, **without the mouse cursor**, windows exactly where AX put them.
A screendump of head 1 before the plug also succeeded and returned a 2560x1440 image (content not inspected), not an error.

| Measurement (host, one QMP client, PPM to the SSD) | head 0 | head 1 |
| --- | --- | --- |
| Time per `screendump` (n=40-60, animation running) | avg 79-100 ms, min 45, max 256-308 | avg 84-96 ms, min 50, max 180-274 |
| Dumps per second including reading and hashing the file | 6.4-8 | 7-7.6 |
| Distinct frames of 60 dumps while a 2000x1000 window animated | 54 (anim on display 0) | 45 (anim on display 1) |
| PNG instead of PPM | not measured | 260-466 ms per dump (2.6/s) |

Screendump is therefore a **fallback of about 10 fps**, same cost for head 0 and head 1.

**VNC on head 1.** Not testable on the running VM. `query-vnc-servers` shows one server (`127.0.0.1:5915`, display `gfx`, head 0).
QEMU 11.1 has `display-update` (changes listen addresses of an existing server) but nothing that adds a server or a head. The argument is
`-vnc 127.0.0.1:16,display=gfx,head=1` (the removed `docs/second-display.md` already writes it into `extra_args` at start when the setting is on). VNC on
head 0 measured 12-20 updates per second to a slow Python client and (comment in `window_streamer.cpp:1752`) 54 fps with the real reader;
whether head 1 matches is unmeasured. RV measured the device's read at about 8 ms for 3840x2400, so there is no reason to expect less.

**Guest behaviour for a display nobody looks at** (the point of the experiment). Window `BIG` (2000x1000, CPU-drawn animation, display link) on
display 0 vs display 1, `com.wsm.winshot` stopped so there was no SCK (stopped and restored, `ax=granted` again):

| Location | animation draws/s | WindowServer CPU | Host reading |
| --- | --- | --- | --- |
| display 0 | 24-57 (typically 30-50) | 71-72% | screendump head 0 |
| display 1 | 36-60 (typically 43-56) | 57-68% | screendump head 1 |
| display 0, with the production winshot streaming it (SCK) | 17-33 | 85-87%, replayd 8-11%, winshot 14-19% | none |

* `NSWindow.occlusionState` stayed visible (8194) on display 1, and the display link ran at the display's rate. **No throttling of a display
  nobody looks at**, no occlusion.
* A second display costs WindowServer no more than the first at equal animation. The SCK stream is what costs (consistent with section 8
  of the feasibility doc).
* Pointer crossing: the guest cursor is not in the framebuffer image, so a crop never contains an arrow.

## 4. Input to a window on display 1

QMP `input-send-event` with absolute axes, `device":"gfx","head":N` (what `QmpUnixClient::send_mouse_click` sends):

* **`head` is ignored.** The device has one `usb-tablet`. The tablet's 0..32767 range is mapped by macOS **over the display the guest
  cursor is currently on**, not over the whole desktop and not over head 0: with the cursor on display 1, `x=16383` (0.5) put it at
  `x=3840` (display 1's centre); with the cursor on display 0, the same value gave display 0's centre (1280). `x=32767` is the display's last pixel.
  Pixel = `v * W / 32768` (1900 -> 148.4 on a 2560-wide display).
* **The cursor cannot cross displays with absolute events.** From display 0 the maximum x stays on display 0 (`x=2560`), and QMP
  `rel` events do nothing (no relative device). Crossing needs a guest action.
* QEMU drops an absolute move whose value equals the last one sent (the existing code nudges by 64 first for that reason). After a
  guest-side warp send a different value first.

**What worked end to end.**

1. Guest: `CGWarpMouseCursorPosition(2600,200)` on display 1 (a 10-line tool; `cursor=(2600,200)` confirmed through `CGEventGetLocation`).
2. Host: `input-send-event` abs `x=1900,y=6900` then `btn` down and up (left).
3. A logging test window (raised first: a window behind another receives nothing) logged
   `down local=(138,231) globalNS=(2708,1137)` and `up`, equal to the expected `(2708.4, 303.2)` in CG coordinates.

Keyboard events go to the key window whatever display it is on (`usb-kbd`), as today.

The same trick was used the other way: the cursor on display 1, a warp to display 0, then an abs click on a permission prompt on display 0
worked and dismissed it. Therefore the host must keep a `pointer_display` and, **before any abs event for a different display, ask the guest to
warp** (a `WARP x y` command in `wsm_winshot`, which has Accessibility and an open socket; `CGWarpMouseCursorPosition` needs no permission).
Extra cost: one guest round trip when the target display changes (a few ms), not per event.

Pointer to screen mapping the host must use, per display `d` with size `W x H`: `v_x = clamp(floor((px + 0.5) * 32768 / W), 0, 32767)` and the same for y.
Today `queue_abs` (`window_streamer.cpp:2358`) divides by `(sw - 1)` of display 0 only.

## 5. The window list

The reporter is the JXA loop in `window_streamer.cpp` (`CGWindowListCopyWindowInfo(1|16)`, "W" lines) plus `wsm_winshot list`. Both use
`kCGWindowBounds`, which is the **global desktop space, top-left origin**. Verified: windows on display 1 came back as `x=2580..4520`,
`y=40..1400`, equal to the AX frames. Nothing filters by display (the filter `b.Width > 2*scrW` is about backdrops).
What assumes display 0 only: `S w h` (main display size, `CGDisplayCopyDisplayMode(CGMainDisplayID())`), `fit_offscreen_windows`
(`sw`,`sh`), `queue_abs`, `compositor_.set_guest_screen`, `edge drags`. Windows on a Space that is not showing (fullscreen on display 1 hides the rest) are
not in the on-screen list at all.

## 6. HiDPI, scale and cropping alignment

Display 1 is 1x: one CoreGraphics point is exactly one framebuffer pixel, the frame is 2560x1440 for a 2560x1440 mode, CG bounds are
integers. A window's crop rectangle is `(x - 2560, y, w, h)` of the head-1 frame. The pixel-exact check was a comparison of AX frames with the
screendump (windows at `(2580,40)` sat at framebuffer `(20,40)`). No fractional scaling, nothing to align.
Caveats: (1) the screendump size follows the configured `resolution`, not the guest's mode (section 1, stretched), so always read the
frame's width and height from the image and compare with `CGDisplayBounds` before cropping; (2) windows have shadows 20-40 px wide in the frame; crop to
the window bounds and mask the rounded corners with `round_window_pixels` (the canvas is a flat dark colour, so a corner shows that
colour, as in the legacy crop path); (3) translucent windows show the canvas colour, not the Windows desktop.

## 7. Recommended design

### Concept

When window mode starts (and the Mac is up with the driver loaded), WSM plugs display 1 and arranges every window it streams on it, packed
without overlap with gaps. The host reads display 1's framebuffer once per frame and crops each window from it. The guest SCK helper stays for
fallbacks. WSM owns all window geometry on the Mac, so the Windows window positions no longer need to follow the Mac window positions.

### Components and protocol

1. **Canvas state machine (host, `window_streamer.cpp` or a new `canvas_display.hpp/.cpp`).** States: `Off`, `Plugging`, `Ready`, `Degraded`.
   Entry: window mode on and setting on and `display-changes` true. `Ready` needs: connected mask has bit 1, guest `DISPLAYS` reports a
   second display with the expected bounds, first frame read, winshot `ax=granted`.
2. **Layout engine (pure, unit-testable; new `canvas_layout.hpp`).** Input: the canvas rect (`CGDisplayBounds` of display 1 minus the menu bar), the
   list of windows to place with their desired size, the current assignment, a gap (48 px). Output: `wid -> rect`. Shelf or skyline
   packing; stable (a window keeps its slot while it fits; growth moves it to a slot that fits, or to the end); no overlap; all inside the
   canvas; returns `unplaced` windows when the canvas is full. Honour reported sizes (`PLACED`) over requests.
3. **Placement (host to guest).** Existing `PLACE <wid> <x> <y> <w> <h>` (`winshot_protocol.hpp:180`). New in `wsm_winshot.m`:
   * `WARP <x> <y>` -> `WARPED <x> <y>`: `CGWarpMouseCursorPosition` in global CG coordinates (section 4).
   * `DISPLAYS` -> `DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;...` from `CGGetActiveDisplayList`/`CGDisplayBounds` (replaces the host's guess; sent
     on connect and when it changes; the JXA reporter's `S` line stays for display 0).
   * `WINSTATE <wid>` -> `WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1` (so the host classifies windows).
   * `FULLSCREEN <wid> 0` -> `OK`/`ERR` (sets `AXFullScreen=false`, to bring a window back to the canvas).
   Optional: `ARRANGE` to force display 1 to `(w0, 0)` through `CGConfigureDisplayOrigin` (macOS already did it right).
4. **Reader (host).** Generalise `vnc_loop` (port 5915, `fb_`) into a class instantiated for port 5916 (`sd::kVncPortHead1`) and `fb1_`; fallback `dump_loop` with `head` as
   a parameter (`capture_screendump_ppm(path, head)`); output pixels in the same BGRX form as `fb_`. The canvas capture path crops from `fb1_` only the dirty rect
   of each window, then applies `round_window_pixels`; no `cover`, no `clean/settled` masking, but a **settle check**: crop a window only when its reported
   rect equals its assigned rect and the rect has been stable for 2 list updates (`stack_changed_ms_`-like, about 100 ms).
5. **Window classification (host).** On the canvas: layer 0, `AXStandardWindow`, not fullscreen, not minimized, size <= canvas visible size, owner not in the
   skip list. Not on the canvas (stay on display 0, current Step A/legacy/SCK path): fullscreen windows, windows larger than the canvas, windows
   with layer != 0 (menus, popups, tooltips; they appear near their parent, on whichever display the parent is on: verified for none, test on the first
   prototype), permission prompts (centered on display 0), windows the layout cannot fit, any window while canvas is `Degraded`. Windows minimized on the
   Windows side are left where they are (not placed, not captured).
6. **Input mapping (host).** `queue_abs(gx,gy)` takes a global point plus its display: if `pointer_display_` differs, send `WARP` for a point in
   the target display and wait for `WARPED` (timeout 200 ms), then send a nudge value and the target value computed as in section 4 for that display's `W x H`.
   A window on the canvas has global bounds `g` (guest rect); a pointer event at window-local `(lx,ly)` is global `(g.x+lx, g.y+ly)`, which is on display 1; display
   = the display whose bounds contain it. Reuse the same logic for display 0 events so the warp-back is automatic. Keyboard unchanged.
7. **Lifecycle.** `Plugging`: `qom-set connected |= 2`, wait up to 5 s for the second display in `DISPLAYS`, expect the 1-2 s freeze of display 0 (suppress
   "stalled" watchdogs for 4 s). `Ready` loop (every window-list update, 50 ms): new window -> classify, layout, `PLACE`; a window whose rect differs from its slot and the user is
   not dragging it -> `PLACE` again (rate-limited to 4/s/window); window closed -> free the slot. `Teardown`: record each window's original frame at first sight, `PLACE` the
   ones still open back, `qom-set connected &= ~2`, expect 1-2 s freeze. Also teardown on WSM exit, VM stop (nothing needed, plug state does not survive a restart),
   and on Settings off. Crash recovery: a stale plug is harmless (windows migrate back on their own at the next unplug).
8. **Fallbacks.** `canvas_ok=false` or `Degraded` (plug refused, `display-changes` false, no `ax=granted`, 3 screendump failures, frame size mismatch with
   `DISPLAYS`): the existing Step A / winshot behaviour for all windows. Per window: any classification "not on the canvas" above.
9. **Settings.** Reuse `second-display.json`, but the meaning changes: `enabled` = canvas on (default off for the first release); remove the
   unused `displays=2` `-global` (the device is already created with `displays=4,connected=1` by reims-ctl; the `-global` is shadowed by the device
   line). Keep `-vnc 127.0.0.1:16,display=gfx,head=1` and the resolution list in `extra_args` (VM start only) when enabled.

### Changes by file

| File | Change |
| --- | --- |
| `src/wsm-runtime/include/wsm/second_display.hpp` | `extra_args`: drop `displays=2`; add the canvas resolution list and `-vnc ...:16,...head=1`; add `Canvas` helpers: `plug_mask(cur)`, `unplug_mask(cur)`, `abs_value(px,size)`, `display_of(point, displays)`; unit tests in `wsm_second_display_tests` |
| `src/wsm-runtime/include/wsm/canvas_layout.hpp` (new) | the layout engine and classification (pure; tests in `tests/`) |
| `src/wsm-runtime/include/wsm/winshot_protocol.hpp` | parsers/builders for `WARP`, `DISPLAYS`, `WINSTATE`, `FULLSCREEN` (next to `place_command`/`parse_place_reply`) |
| `src/wsm-runtime/src/winshot_client.cpp` | `warp()`, `displays()`, `winstate()`, `fullscreen()`; `DISPLAYS` callback |
| `src/wsm-runtime/src/window_streamer.cpp` | `CanvasController` thread; second VNC reader / `dump_loop(head)`; crop from `fb1_`; `queue_abs` per display; skip `fit_offscreen_windows` for canvas windows; classification in `apply_window_list` |
| `src/wsm-core/src/qmp_unix.cpp`, `include/wsm/qmp_unix.hpp` | `capture_screendump_ppm(path, head)`; `qom_get`/`qom_set` helpers (or a generic `execute`, which exists) |
| `src/wsm-runtime/src/runtime_host.cpp` | at VM start, add the canvas args when the setting is on (existing hook at line 385-406) |
| `src/wsm-guest-agent/wsm_winshot.m` | `WARP`, `DISPLAYS`, `WINSTATE`, `FULLSCREEN` commands; `HELLO` gets `v4`/`canvas=1` |
| `src/wsm-guest-agent/common/` | `wsm_place.h`-style pure parsers for the new commands + `tests/guest/` |
| `src/wsm-manager-winui/Sections/DevicesSection.xaml(.cs)` | rename the switch to "Canvas display (experimental)"; show state |
| the removed `docs/second-display.md` | mark the desktop-window plan as superseded by this document; correct the "`-global displays=2`" paragraph |

### Work breakdown (each item is implementable without PC access; the live checks are marked)

| # | Task | Output / test | Size |
| --- | --- | --- | --- |
| B1 | `canvas_layout.hpp`: packing, stability, overflow, classification | unit tests: no overlap, inside bounds, gap kept, stable on resize, overflow list | 1.5 d |
| B2 | the removed `second_display.hpp`: abs mapping per display, plug masks, `display_of`, args | unit tests incl. 2560x1440 centre = 16383/16384, last pixel | 0.5 d |
| B3 | Protocol additions and guest commands `WARP/DISPLAYS/WINSTATE/FULLSCREEN` with pure parsers | parser tests (host and `tests/guest`), `wsm_winshot.m` implementation | 1.5 d |
| B4 | QMP: `capture_screendump_ppm(path, head)`; `qom_get/qom_set`; plug/unplug helper with `display-changes` check and bit handling | unit test of JSON building | 0.5 d |
| B5 | Second reader class (VNC 5916 or screendump head 1), buffer `fb1_` | live test L1 | 1.5 d |
| B6 | `CanvasController`: states, plug, `DISPLAYS` wait, placement loop with `PLACED` feedback, teardown, fallbacks | simulated guest (fake winshot server) tests; live test L2 | 3 d |
| B7 | Capture: crop from `fb1_` for canvas windows, settle check, corner mask; others unchanged | live test L2 | 1.5 d |
| B8 | Input: `pointer_display_`, warp-before-abs, nudge, per-display mapping | fake QMP test of the event sequence; live test L3 | 1 d |
| B9 | Settings, Manager switch, docs | | 0.5 d |
| B10 | Polish: dialogs/sheets, popups, fullscreen exits, Mission Control, Dock, resolution list | live | 3-5 d |

Live checks (needs the owner and the PC):

* **L1 (first, 30 min, one VM restart):** with `-vnc 127.0.0.1:16,display=gfx,head=1` in vm.toml's extra args, run `rfb.py` against port 5916 (copy the script, change the port)
  with an animated window on display 1 and compare to port 5915 (see `docs/window-texture-export-feasibility.md` section 8). Also try
  `-global reims-graphics-pci.resolution=2560x1440,,3840x2160,,3840x2160,,3840x2160` (one size per display, `,,` is QEMU's escaped comma; RV
  `docs/qemu.md:520`; "another count of sizes than `displays` is refused at realize") and see that display 1 offers 3840x2160 and that display 0
  still starts at 2560x1440. **Go/no-go for B rests on the VNC number.**
* **L2:** window mode with five apps, resize and move from Windows, new windows, closing. Compare fps against `wsm window-stats` baselines.
* **L3:** clicks, drags, right-clicks, scroll, key input into canvas windows, click on a prompt on display 0 afterwards.

## 8. Facts, failures and unknowns

Verified: hot plug and unplug by one QMP property; second display 2560x1440 at 1x right of display 0; two menu bars; separate Spaces; screendump head 1 (PPM, about 85 ms,
no cursor); AX placement onto display 1 for six apps incl. an Electron app and a system panel; AX clamps (menu bar, display visible area, minimum 40 pt on the right edge); fullscreen
replaces the whole display's Space and hides the others; minimize; new-window placement rules; no occlusion throttling; WindowServer cost equal per display; the tablet maps over the
current display; head argument of `input-send-event` ignored; warp then abs click lands exactly; the reporter returns global coordinates; unplug returns windows to their display-0 frames;
plug and unplug each freeze display 0 for 1-2 s; a live mode change on the canvas stretches the screendump and shuffles windows.

Failed or not possible: VNC on head 1 live; relative pointer crossing; changing canvas size live without side effects; getting a document sheet (the synthetic Cmd-S did not reach the app).
One side effect to know: a TCC prompt from an `osascript` Automation request appeared on display 0 and had to be dismissed (done, by a host-injected click). Nothing was granted.

Unknown (to be settled by L1/L2): VNC rate on head 1; size list syntax; whether menus and popups of an app whose window is on display 1 open on display 1 (they should, near their
parent) or on display 0; sheets (document-modal) geometry and the window id that CG reports for them; Mission Control and the Dock on display 1; behaviour with
"Displays have separate Spaces" switched off (not needed; separate Spaces is the default here); cost of `read_display_at(1)` on display 0's presents; apps that insist on opening on
display 0 repeatedly (Calculator restores its frame, Finder did not); what happens when a Windows window is dragged larger than the canvas.

## Appendix: commands that worked (host PC, PowerShell/bash)

```
# plug / unplug / state                       (REIMS_CTL_CONFIG_DIR as above)
reims-ctl.exe displays wsm-default --connect 1
reims-ctl.exe displays wsm-default --disconnect 1

# screendump of head 1 on a free QMP socket: {"execute":"screendump","arguments":{"filename":"C:/tmp/h1.ppm","device":"gfx","head":1,"format":"ppm"}}
# (pwsh 7: System.Net.Sockets.UnixDomainSocketEndPoint; Windows PowerShell 5 and this PC's Python have no AF_UNIX)

# guest: displays and modes (compiled with clang -framework ApplicationServices): CGGetActiveDisplayList, CGDisplayBounds, CGDisplayCopyAllDisplayModes
# guest: PLACE through a second helper:  launchctl bootstrap gui/501 com.wsm.stepb.plist   (wsm_winshot serve --port 4446)
#        printf 'PLACE 64 3420 40 900 700\n' | nc 127.0.0.1 4446        -> PLACED 64 3420 40 900 700
# guest: warp the pointer:  CGWarpMouseCursorPosition(CGPointMake(2600,200))
# host: click at display-1 pixel (148,303):  input-send-event abs x=1900 y=6900, then btn down, btn up
```

Guest cleanup: the second LaunchAgent and every test binary and window were removed; `com.wsm.winshot` is running with `ax=granted`, display 1 is unplugged, the
user's windows are back at their original frames (Terminal 954x719 instead of 954x724: character-cell rounding).
