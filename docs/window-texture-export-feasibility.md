# Exporting Mac window textures from the vGPU: feasibility

Status: research only (code read plus read-only probes on the live Mac, 2026-12-10). Nothing was changed, built or deployed.
Step B (canvas display) was probed live afterwards: see `docs/step-b-canvas-display.md`.
Source trees: `C:\wsmq\reims-vgpu` (call it RV), `C:\wsmq\metal2vulkan-wsm` (M2V), this repo.

## Recommendation (short)

1. **Do not build per-window texture export.** The GPU never sees "a window" as one texture, and what it does see
   (Core Animation layer surfaces sampled by WindowServer's composite) lacks the shadow, blur, vibrancy and corner
   effects that WindowServer applies while compositing. Rebuilding a window from those would mean re-implementing
   Core Animation's renderer on the host. Cost: months. Risk: high. Gain: unproven.
2. **The slowness is mostly WindowServer's own extra work for ScreenCaptureKit, so remove the capture, not the copy.**
   The cheapest big win is host-side cropping of the display framebuffer for every window that is fully visible. The
   host already does this (the legacy crop path; VNC measured 54 fps during a Safari animation in
   `window_streamer.cpp:1752-1756`). Use ScreenCaptureKit only for windows that are covered or in motion.
3. **Medium-term, the right "deep" solution already exists in the driver: up to 4 Reims displays, each scanned out
   straight to the host.** The live VM was started with `displays=4,connected=1`, so displays 1-3 can be plugged in
   at run time. Park the Mac windows on a hidden, non-overlapping "canvas" display and crop them on the host. No guest
   capture helper, no SCK, no per-window GPU work.
4. **First experiment (a few hours, no new code):** (a) with an animated window, compare WindowServer CPU and fps for
   the winshot path against the crop path; (b) plug display 1 in and screendump head 1. Details in section 6.

## 1. What the vGPU sees

**Facts from the code.**

* WindowServer on macOS 26 composites with Metal through an IOSurface "display pipe" on IOGPU (RV
  `docs/graphics-kext/design.md:1541`, decision 15). Without our accelerator it falls back to a software compositor
  (`design.md:356`, decision 12). The Mac here does use the accelerator: `system_profiler` reports "AMD Radeon RX
  5700, Metal 3, Reims Display 2560x1440", and the WindowServer sample shows `-[RgfxMetalDevice rgfxRingDoorbell:]`
  and a thread `com.reims.rgfx.slabs`. (`docs/amd-gpu.md` still says "does not work today". That page is stale.)
* The first render pass the guest submits uses `UberCompositeVertex/UberCompositeFragment` (`docs/amd-gpu.md:13-17`):
  one uber shader that samples many layer textures per draw.
* **Display output is one surface per display.** WindowServer renders the frame into an IOSurface and sends
  `PRESENT_SURFACE` for display i. The log excerpt in `docs/amd-gpu-qemu-log-excerpt.txt:189-250` shows the display
  rotating among IOSurfaces 1, 2, 3 ("the display shows IOSurface N (was M; 0 is the scanout)"). The present queue
  is RV `crates/reims-vgpu/src/graphics/present.rs:1-80`.
  The "never-drawn IOSurfaces" of `docs/amd-gpu.md:26` are exactly these display surfaces: after the Vulkan device
  was lost on the old AMD driver, the guest kept presenting frames whose composite buffers had failed.
* **Per-window inputs do reach the host, but as raw layer surfaces.** IOSurface.kext allocates "CAMetalLayer drawables
  and window backing stores" in guest RAM (`design.md:508-513`, decision 14). When WindowServer samples one, the
  bundle sends `TEXTURE_FROM_IOSURFACE` carrying the surface's **global IOSurfaceID**, plane, size and pixel format
  (`crates/reims-vgpu-graphics/include/reims_graphics_wire.h:8863-8900`, `RgfxSurfaceFacts` at 8666-8695). The host
  names its texture by that id ("the host names the texture by the surface's id, so a present of the surface finds
  it", `design.md:3657`). The surface's guest pages are the CPU copy. The GPU copy is a VRAM "device cache", synced
  only when the CPU locks the surface or the GPU uses a CPU-written one; "surfaces the CPU never touches are never
  copied" (`design.md:508-520`). Where the device offers `SURFACE_PAGES`, the host maps the surface's guest pages in
  place instead (`design.md:521-545 ("Today")`).
* So the host can in principle enumerate (id, size, format, pixels) for every texture WindowServer samples. It cannot
  tell which window an id belongs to, and a window is not one texture:
  * Core Animation layer trees are rendered inside WindowServer (the `com.apple.coreanimation.render-server`
    thread, `CA::Render::Updater::prepare_layer0` in my sample). A window is a tree of layers (CPU-drawn backing
    tiles, Metal layers, image layers, masks).
  * Shadows, rounded corners, backdrop blur, vibrancy and the menu bar translucency are produced by WindowServer's own
    passes, which read the framebuffer built so far. None of these exists as a texture the app made.
  * Route 2 in `design.md:1466-1500` shows that putting the presented surface in place made things much worse (169 MB
    per present over the link). That is about display surfaces, not windows, but it shows how sensitive the
    composite is to where its surfaces live.

**Live probe** (SSH session, read-only; source built and deleted in `/tmp`): 1 online display (2560x1440, "builtin"),
77 windows listed (52 at layer 0, 20 on screen). `IOSurfaceLookup(1..20000)` found **0** global surfaces from the
SSH (non-Aqua) session, so app surfaces are not global to user space. User space has no public way from window to
IOSurface. In SkyLight, `SLSCopyWindowProperty`, `SLSHWCaptureWindowList` and `SLSCaptureWindowsContentsToRectWithOptions`
exist; none of my guesses for a "get window surface" symbol did (`SLSGetWindowSurface`, `CGSGetWindowSurface`,
`SLSCopyWindowBackingIOSurface`, ...). That list is not exhaustive.

**Answer to Q1.** Per-window layer surfaces reach the host as separate textures (inputs of the composite), identified
only by IOSurfaceID. Final window pixels never exist as a texture. The only complete image is the display surface.

## 2. Could the host get each window's texture over the existing channel?

What it would take, and why it is not worth it:

| Piece | State | Work |
| --- | --- | --- |
| IOSurfaceID to window id map | No public API. Private SkyLight names unknown; SIP is on (`csrutil status`: enabled), so no injection into WindowServer or Dock | Reverse engineering of SkyLight each macOS release. Or heuristic match by size and pixel format (ambiguous with several windows of equal size) |
| Final appearance (shadow, blur, vibrancy, mask, scale) | Computed by WindowServer in the composite | Cannot be recovered from layer surfaces without replaying the composite. Not available from the wire |
| Driver side | Wire already carries id, size, format. No host API lists live textures or exports one | New C API in `reims_vgpu.h` (list and export by id, with locking against the guest's writes); new handle table in `graphics/`; the surface's writers and sync rules (`RgfxSurfaceWriters`, `design.md:3306`) must be honoured |
| Vulkan to D3D11 | M2V has `OpaqueWin32` export (`metal2vulkan-runtime/src/export.rs:32`) and D3D11 NT-handle **import** (`d3d11.rs:1`) | Fine on one GPU. **Not usable across GPUs** (see below) |
| macOS side | WindowServer reuses and re-tiles layer surfaces; ids change | Handle table must follow create/destroy and tiling |

**Cross-GPU cost.** Here the vGPU runs on the AMD RX 5700 (`MESA_VK_DEVICE_SELECT`); the monitors, the desktop and
the compositor's `D3D11CreateDevice(nullptr, HARDWARE)` (`compositor.cpp:412`, default adapter) are on the RTX 3060
(`Win32_VideoController` shows only the NVIDIA card with a mode). An OPAQUE_WIN32 handle exported by AMD's Vulkan
cannot be opened by NVIDIA's D3D11 (opaque handles are device-specific). The route is: AMD GPU copies the texture to a
host-visible buffer (system RAM), the CPU or DMA hands the pointer to the NVIDIA device, `UpdateSubresource` or a
staging texture uploads it. Cost at 2560x1440 BGRA = 14.75 MB per frame, so 442 MB/s at 30 fps, 885 MB/s at 60 fps,
each way. On any PCIe 3.0 x8 or better link that is under 15% of bandwidth and roughly 1.5-3 ms read-back plus 1.5-3 ms
upload per frame (estimates, not measured here). The cost is a little latency, not a throughput wall.
Two RV measurements bound the bad case: with the compositor on another GPU over PCIe 3.0 x4 the link carried 1.83 GB/s
(14.8 ms per 27 MB sync) and the guest lost 11-30% of its frames (`design.md:1395-1440`). Moving the compositor to the
AMD GPU would remove that copy only for the D3D11 step; DWM would then copy across adapters itself to reach the NVIDIA
monitor, so there is no real saving. Keep the compositor on the GPU that drives the monitors.

So copying is not the problem in any design. The guest's WindowServer is.

## 3. Cheaper alternatives

### 3a. Display framebuffer plus host crop (already partly built)

Facts:

* The host already receives the whole display. QEMU runs `-vnc 127.0.0.1:15,display=gfx`. The reims device reads the
  display back on the library's thread (`rvg_graphics_device_read_display_at`) and QEMU copies it into the console
  surface (`reims-graphics-pci.c:2190-2235`; read semantics `crates/reims-vgpu/src/graphics/read.rs:1-30`). The
  read draws the shown surface into a BGRA texture and reads it back; a measuring build took about 8 ms a read at
  3840x2400 (`design.md:1522-1530`).
* `WindowStreamer::vnc_loop` (`window_streamer.cpp:1575`) fills `fb_`; the capture loop crops windows from it. The
  comment at `window_streamer.cpp:1752-1756` records **54 frames a second, 18 ms apart, during a Safari animation**
  from VNC, against about 23 from screendumps.
* The reason winshot (ScreenCaptureKit per window) was added is occlusion: pixels of a covered window belong to the
  window on top (`docs/per-window-capture.md`, "Problem"). The crop path masks them (`cover`, `clean`, `settled`) but
  depends on a window list that lags the pixels.
* What SCK costs the guest: each stream makes WindowServer render that window again into a capture surface, and
  replayd handles the frames. `docs/window-mode-resize.md` section 5 records that static windows reported "damage" at
  20 fps and kept WindowServer and replayd busy, and that the fastest case was capped at 26-29 fps with the Mac "software
  compositing, WindowServer saturated". A display capture adds **no** WindowServer work: the display is composited
  once anyway.

Design (hybrid, per window, chosen by the host):

* "Clean" window = topmost at every pixel of its rect (guest z-order and rect list, which the host already has),
  not currently moving or being resized, no popup over it. Take its pixels from the display framebuffer. Zero guest
  cost. Keep `round_window_pixels` for the corners.
* Otherwise (covered, moving, resizing, translucent over unknown content): keep winshot/SCK, as today.
* Windows partly covered keep their last good region (existing `clean` logic) or use SCK.

Limits: vibrancy and translucency show the Mac wallpaper behind them, not "nothing" as with SCK alpha. A solid
dark wallpaper hides this; the legacy path had the same property. Menus and popups are separate windows and are cropped
the same way. Resize needs window rect and frame to match: the rect arrives over the bus and may lag a presented frame by
a few ms, so crop during resize only if the host can tie a rect to a frame (see risks).

### 3a'. Hidden canvas displays (the "virtual display per window" idea, done with real Reims displays)

* Reims supports 1-4 displays (the removed `docs/second-display.md`; RV `design.md:4389-4560`, "Multiple displays";
  `crates/reims-ctl/src/qemu.rs:623`: `displays={DISPLAYS_MAX}`). **The running QEMU command line has
  `reims-graphics-pci ... displays=4,connected=1`** (read from the process). Display 0 is always plugged; displays 1-3
  plug in and out while the VM runs (`reims-ctl displays NAME --connect N`, QMP `connected` property;
  `design.md:4445-4458`), no VM restart.
* Each display has its own scanout room, mode, vblank, presents and a QEMU console with its own head, so
  `read_display_at(i)` and QMP `screendump head=i` / `-vnc ...,head=i` give display i's frame
  (`docs/qemu.md:148`). Rooms: display 0 gets the 128 MiB scanout span (about 32 Mpixel); displays 1-3 get 85.3 MiB each
  in BAR 5 (6016x3384 fits; `design.md:4460-4481`). Per-display sizes: the `resolution=` property accepts one size per
  display (`reims-graphics-pci.c:66-80`); the VM today gets `-global reims-graphics-pci.resolution=2560x1440` (one value,
  for display 0 and the others that follow it).
* The Mac window layout is the host's: put each window on a hidden canvas display (1-3) at host-chosen, non-overlapping
  positions with gaps for shadows. Then crops are exact and there is no occlusion problem, no cover masking and no SCK
  for anything but popups that overlap. Menus are windows above their parent and are cropped as now.
* Costs and unknowns:
  * Moving windows needs Accessibility (`PLACE` in winshot; `ax=denied` in the HELLO of the test VM) or the host's
    edge-drag input. Unattended grants exist (`docs/unattended-grants.md`).
  * The "CGVirtualDisplay" private classes are present in the guest (`CGVirtualDisplay`, `...Descriptor`, `...Settings`
    all found), but a virtual display has no framebuffer the host can read: WindowServer composites it and only a guest
    capture (CGDisplayStream) hands out frames. It would still need a guest helper and would not remove guest capture.
    Real Reims displays are better because they are scanned out through the normal present path.
  * A plug pauses display 0 for about 1.1-1.2 s once (`design.md:4497-4505`; measured on macOS 26.7.2). Do it once
    at the start of window mode, not per window.
  * A device snapshot is refused while display 1+ is plugged (`design.md:4482-4488`): conflicts with WSM snapshots
    (`docs/snapshots.md`) unless unplugged first.
  * Host cost scales with display area, not damage: one read of a 3840x2160 display is 33 MB, a 6016x3384 one 81 MB.
    Keep canvases small (2560x1440 or 3840x2160), and/or add a tile-damage read (RV has a prototype, not landed:
    `x4link-damage`, `design.md:1522`).
  * Not verified: how a hidden display's mode is chosen under `-display none` (the library offers the `resolution`
    entry for each head, default 1920x1080), whether macOS places new windows there, and whether Spaces/Mission Control
    settings ("Displays have separate Spaces") change menu-bar placement on display 1. Each needs one test boot.
  * macOS marks every Reims display "Built-in" (`design.md:4516`): cosmetic.

### 3b. SIP-off injection (yabai style)

yabai's scripting addition injects into Dock to call SkyLight functions that need the Dock's connection rights: move
and order other apps' windows, change opacity and shadow, switch Spaces. It does not offer cheaper pixels. Capturing a
window still means WindowServer composites it separately (what `SLSHWCaptureWindowList` and SCK do, 20-100 ms measured in
`window-mode-resize.md` section 5). Injecting into WindowServer itself to publish per-window surfaces would be a hook into a
closed, per-release private C++ renderer. It needs SIP off, which this project avoids (SIP is on here; grants are made
during one relaxed boot, `docs/architecture.md:121`), breaks with each macOS update, and the WindowServer CPU load (CA
layer preparation, Metal encode, doorbells) stays. Only worth it for window placement (the AX route is enough). Not
recommended.

### 3c. GPU-side damage from the command stream

The host knows presents and could diff tiles on its GPU (RV's `x4link-damage` prototype: 6.27 MB of a 29.7 MB frame
changed per present on average over the walk). That reduces **host** work (read-back, VNC, bus), not the guest's
WindowServer work, which is the limit. Useful as an add-on to 3a/3a' for large canvases, and for the compositor's upload
size. As a primary fix it addresses the wrong bottleneck.

## 4. Why windows reach only about 18 fps: evidence

* Measured pipeline stages (`window-stats`): capture ~10 ms, diff+copy ~15 ms, encode 2-3 ms, transfer 3-5 ms: ~31-33 ms
  if serial, so a pipeline alone would reach 30 fps. 18 fps means the next frame is not ready: SCK delivers a frame only
  when WindowServer has rendered it, and WindowServer is at 85-100% (`window-mode-resize.md`: resize "limited by the Mac
  itself ... WindowServer saturated").
* A 4-second `sample` of WindowServer on the live Mac (idle-ish moment, `top` 48-75%): main thread
  `ws_main_thread` > `CGXRunOneServicesPass` > `update_display_callback` > `CGXUpdateDisplay` >
  `WS::Updater::UpdateDisplays` > `prepare_coreanimation` > `CA::Render::Updater::prepare_layer0/prepare_sublayer0`
  (recursive layer-tree walk, CPU). 478 of 1988 samples in the display update timer, the rest waiting. The guest has 5
  vCPUs on WHPX and a load average of 7, so every extra render client (SCK streams, replayd) competes with the compositor
  itself. I did not capture a sample during a large animation, so the split between composite and capture work is
  unmeasured; section 6 gives the experiment.

## 5. Best option: design, effort, risks, gain

**Recommended path in two steps.**

Step A: hybrid crop (host only, mostly existing code)
* Components: `window_streamer.cpp` capture loop; `winshot_client.cpp`.
* Change: per-window source selection (`clean && !moving` -> crop from VNC `fb_`, else winshot). Unsubscribe the winshot
  stream (`UNSUB`/`SUB`, `winshot_protocol.hpp`) for crop-served windows, so WindowServer stops rendering them. Keep a
  fallback when `vnc_live_` is false.
* Edge handling: hysteresis of about 250 ms after a stack change (existing `settled`), alpha from `round_window_pixels`.
* Effort: 3-5 days including live tuning of the lag between rect and frame. Risk: low; the old path is the fallback.
* Gain (estimate): a large, frontmost, animated window drops one capture render per frame. Expect 30-50 fps instead
  of 18 (VNC alone measured 54 fps; the step also removes capture 10 ms + diff 15 ms from the guest and host loop).
  Latency roughly neutral: -25 ms (capture and diff) +16-24 ms (VNC refresh interval and read-back). Resize improves only if
  rect and frame can be matched; otherwise keep SCK during resize.

Step B: canvas display(s) (driver-supported, needs a test boot)
* Components: `RuntimeHost::apply_profile` (QEMU args: per-display `resolution=` list, `connected=` mask; see
  the removed `second-display.md` for the existing plumbing and its test plan); a second reader on `head=1` (the "second VNC reader" item
  in the removed `second-display.md`); `WindowStreamer` layout engine (assign windows to canvas rectangles, PLACE via AX);
  `wsm-guest-agent` (window placement and display arrangement, `wsm_winshot.m` `PLACE`).
* Gain: occlusion eliminated by construction for most windows; guest capture helper idle; WindowServer composites one extra
  display and presents it.
* Effort: 2-3 weeks (second reader and layout engine 1 week, AX placement and per-app quirks 1 week, popups, Spaces,
  snapshots and polish 1 week). Risks: Mac windows have minimum sizes and per-app placement; macOS moves windows off an
  unplugged display; one full-display read per frame costs host CPU/PCIe at 4K; a 1.2 s freeze on first plug; macOS 26.x
  WindowServer behaviour on a "built-in" second display is untested here.

**Full per-window texture export (what was asked):** 6-10+ weeks, needs new driver API and a macOS-26-specific private-API
reverse-engineering effort, cannot reproduce effects, depends on SIP-off or fragile heuristics. Expected gain over step B
is small (the guest still composites everything for the display). Not recommended.

## 6. Cheap experiments to run first (none done here)

1. **Crop vs winshot cost (no code, 1-2 h).** Run the animated test app in a large window. For 60 s each, measure
   `top -pid <WindowServer>` over SSH and `wsm window-stats` with (a) winshot active (default) and (b) the winshot stream
   unsubscribed so the window uses the crop path (set `WSM_WINSHOT` as in `per-window-capture.md`, or stop `com.wsm.winshot`).
   If WindowServer CPU drops by tens of points and fps rises, step A is justified at once.
2. **Second display (needs the owner's go; plug in/out is not read-only).** `reims-ctl displays wsm-default --connect 1`
   (device already has `displays=4`), then in the guest: `system_profiler SPDisplaysDataType` should list two displays;
   `screendump` on `wsm-cap.sock` with head 1 returns display 1. Move a window there with the Dock/drag. Record the 1.2 s pause,
   the mode offered (1920x1080?) and the per-frame cost of `read_display_at(1)`.
3. **Per-window textures visible? (1 day, kept in the driver build, off by default).** Log each `TEXTURE_FROM_IOSURFACE`
   (iosurface_id, size, format, creation order) in RV `graphics/` with `REIMS_VGPU_LOG=debug` while opening and closing one
   window of a known size, then check whether one id appears with the window's backing size (x2 on Retina) and what else
   appears (tiles, shadows, blur targets). This answers "is the window one surface?" with data. It needs a VM start with an
   env var (not done: the VM config must not be touched).

## 7. Unknowns

* Which private SkyLight call (if any) returns a window's backing IOSurface id on macOS 26.7: not found by name; not searched
  by disassembly.
* How much of the 85-100% WindowServer load is the compositor and how much is SCK: unmeasured under animation.
* Hidden-display mode selection and window placement behaviour under `-display none`.
* Whether `read_display_at` of a second display slows display 0's presents (the device serialises reads: "one read of a
  display runs at a time", `docs/qemu.md:555`).
* Compositor adapter: `D3D11CreateDevice(nullptr...)` picks DXGI adapter 0; on this PC that is expected to be the NVIDIA card
  but it is not pinned in code.

## Appendix: probe output

```
online displays: 1 (display 0 2560x1440 builtin=1)
CGVirtualDisplay / Descriptor / Settings: present (private classes)
Metal device: AMD Radeon RX 5700 lowPower=0 unifiedMem=0
SkyLight: SLSCopyWindowProperty found, SLSHWCaptureWindowList found, SLSCaptureWindowsContentsToRectWithOptions found,
  SLSGetWindowSurface/CGSGetWindowSurface/SLSCopyWindowBackingIOSurface not found
windows total=77 onscreen=20 layer0=52
IOSurfaceLookup(1..20000): 0 found (SSH session)
csrutil: enabled; boot-args: keepsyms=1 tlbto_us=0 vti=9
QEMU: reims-graphics-pci,id=gfx,...,displays=4,connected=1 ; -vnc 127.0.0.1:15,display=gfx ; -display none
Host: NVIDIA RTX 3060 drives the monitors; AMD RX 5700 hosts the vGPU
```

## 8. Measured (2026-12-10, live Mac, experiment #1)

Setup: test app `anim` (AppKit, 2000x1000 window, 40 moving rectangles redrawn every CADisplayLink tick, logs its own
draws per second). Mac guest on a 2560x1440 display, load average about 10 before the test (Spotlight indexers and
`kernel_task` were busy; numbers are noisy). Each case is about 25-30 s of `top` samples over SSH. Case B stopped the
`com.wsm.winshot` LaunchAgent (`launchctl bootout`), so no ScreenCaptureKit stream existed; the host then used its
existing VNC crop path for the same window. Winshot was restored afterwards (ax=granted).

| Case | anim's own fps | WindowServer CPU | replayd / winshot CPU | fps delivered to Windows |
| --- | --- | --- | --- | --- |
| A: winshot (SCK) stream on | 33 (30-38) | 79-91% | replayd 11-14%, wsm_winshot 16-20% | 6-11 fps (`window-stats`; capture 16-21 ms) |
| B: no SCK stream, window cropped from VNC | 44 (30-53) | 37-45% | replayd not in top, no winshot | 15-21 fps (existing crop path, host `window-stats`) |
| C: `wsm desktop --windowed` (whole display via VNC, no SCK) | 48 (40-53) | 51-60% | none | about 23 frames rendered/s (`frames_rendered` 800 to 1383 in about 25 s) |

Raw VNC (head 0, `127.0.0.1:5915`, a plain Python RFB client, raw encoding): 12-13 updates/s, each about 2.0 Mpixel
(the animated window), interval p50 72-76 ms, p95 115-120 ms. This is a slow client; it only shows the QEMU VNC server
delivers at least that much.

Reading: the SCK stream roughly doubles WindowServer's CPU (about 85% to about 40%) and costs the animation about a quarter
of its frame rate (33 to 44-48 fps). The window's delivered rate in A (6-11 fps) is lower than the animation's own rate, so
capture and pipeline, not the animation, are the limit there. Dropping SCK for a clean, frontmost window about doubled the
delivered rate (to 15-21 fps). The display-framebuffer viewer reached about 23 fps for the whole display. Section 4's
"VNC measured 54 fps" was not reproduced for this 2.0 Mpixel animation.

Caveats: single runs, a busy guest, no latency measurement (VNC interval figures above are the only timing), host CPU
for the desktop viewer was about 0.2 core in `wsmd` while `qemu-system-x86_64` used about 1.9 cores in total (VM included;
no idle baseline). The anim draws on the CPU into a layer-backed view, so the load is WindowServer compositing of a
large CPU-backed layer, not a Metal workload. Window-stats in B were taken while the host fell back to the crop path
automatically ("bus session ended without HELLO"), which is the same code as the hybrid step A would use.
