# Shell integration notes (branch feature/shell-integration)

Hotkeys: `hotkeys.md`. Live CPU caps: `host-resources.md`. Audio: `audio.md`. This page covers thumbnails, frames, DPI and drag and drop.

## Taskbar / Alt+Tab thumbnails (roadmap #11)

Mac windows are `WS_EX_NOREDIRECTIONBITMAP` windows with a DirectComposition swap chain, so it was unclear whether DWM could draw their
thumbnails. Measured with `tests/wsm_dwm_thumbnail_probe.cpp` (real compositor window, synthetic four-colour frame, `DwmRegisterThumbnail`
onto a probe window, screen read back; no Mac needed):

| | window visible | window minimized |
|---|---|---|
| WSM draws iconic bitmaps (`set_iconic_thumbnails(true)`) | four colours (screenshot below) | four colours |
| Windows draws them (default) | four colours | four colours |

So on this PC (Windows 11 build 26200) **DWM already thumbnails these windows live, visible and minimized**, and forcing
`DWMWA_FORCE_ICONIC_REPRESENTATION` would make them static. The iconic path is therefore implemented but **off by default**
(`runtime\config\iconic-thumbnails` marker, `GET/POST /api/settings/iconic-thumbnails`, Manager Settings > Windows integration) as the
fallback for Windows builds or GPUs that show blank thumbnails.

Implementation: `present_bgra_frame` keeps a CPU copy of the frame (dirty rows only, only while enabled); `WM_DWMSENDICONICTHUMBNAIL` and
`WM_DWMSENDICONICLIVEPREVIEWBITMAP` answer with a DIB made by `thumbnail.hpp` (box resample, then letterboxed into the exact box DWM asked
for, because DWM stretches the bitmap to its own box, which has the screen's aspect, not the window's); `DwmInvalidateIconicBitmaps` at most
once a second after DWM has asked. Pure helpers are unit tested (`wsm_thumbnail_tests`).

Evidence: `docs/media/shell-integration/dwm-thumbnail-probe.png` (iconic, visible), `...-minimized.png` (iconic, minimized),
`...-native-minimized.png` (Windows' own, minimized). The taskbar's hover card itself was not screenshotted, only DWM's thumbnail API.
Not tested: real Mac windows, the taskbar hover UI, Alt+Tab.

## Window chrome: Mica, Acrylic, dark and light title bars (roadmap #13)

`shell_frame.hpp` (`apply_frame`, pure decisions tested by `wsm_shell_frame_tests`, which also checks DWM accepted the attribute on this PC):
- **Manager window**: Mica (`DWMWA_SYSTEMBACKDROP_TYPE` = 2) on Windows 11 22H2 (build 22621) or later with transparency effects on,
  nothing elsewhere. The title bar used to be forced dark; it now follows `AppsUseLightTheme` and is re-applied on `WM_SETTINGCHANGE`
  (`ImmersiveColorSet`): dark gets the Manager's own near-black caption, light hands the colours back to Windows. Rounded corners always.
  The WebView was already transparent, so the page's own background decides what shows through.
- **Quick launcher palette**: dark/light and rounded corners. **No backdrop**: its client is painted by GDI controls, and extending glass
  under GDI text gives alpha-0 (invisible) text; tried, screenshot showed white-on-light text, rejected. `Kind::Flyout` (Acrylic) exists for a
  future XAML/WebView flyout.
- **Desktop-mode toolbar**: not changed. It is a `WS_EX_LAYERED` window drawn with per-pixel alpha, and layered windows do not get system backdrops.
- **Tray menu**: the native popup menu already gets Windows 11's own acrylic and rounded corners; nothing to add.
- **Streamed Mac windows**: deliberately not touched. Their pixels are opaque Mac content (window shape and shadow come from the frame itself,
  `DWMWCP_DONOTROUND` + no border for popup-style windows), so a backdrop would never be visible and Mica would only tint the title bar of the
  frameless ones.

## Fractional DPI and mixed monitors (roadmap #12)

Today a Mac window's frame is one guest pixel per point (the guest display is fixed at VM start), shown at `frame / density x UI scale`.
At 125/150 % Windows scaling, DirectComposition stretched that bitmap bilinearly, which blurs text and 1 px lines.

**Done: native device pixels with a GPU Catmull-Rom pass** (`set_native_resample`, `runtime\config\native-resample` marker,
`GET/POST /api/settings/native-resample`, Manager Settings > Windows integration; **off by default**, experimental). The frame lives in a
shader-resource texture and a 9-tap bicubic pixel shader draws it into a composition swap chain that is exactly the picture's size in device
pixels (`window_native_info`), placed at an integer offset. Windows shown 1:1 keep the old path. The swap chain follows the window size, so Snap,
maximize, drag between monitors (`WM_DPICHANGED` re-layouts) all keep one texel to one device pixel after the resample.
Probe (`wsm_dpi_probe`, real compositor, 400x300 synthetic frame at 150 %, screen read back): worst contrast of a pattern of 1 px lines
169/255 with DirectComposition's bilinear scaling vs 217/255 with the bicubic pass; a hard edge stays 2 px wide in both.
Screenshots: `docs/media/shell-integration/dpi-bilinear-vs-bicubic.png` (left bilinear, right bicubic, 4x zoom) and `dpi-native-150.png`.

**Not done: guest-side Retina.** More real pixels per point need a HiDPI guest framebuffer. `wsm_winshot` already captures at the guest's
`pointPixelScale`, which is 1.0 on the 1x virtual display, so asking it for 2x would only upscale in the guest. The real route is a 2x guest
display mode (a HiDPI "scaled" resolution on the reims display, fixed at VM start, so it needs a restart and a bigger frame budget); not attempted
here, and not something this work may do to the owner's VM.
Not tested live: real Mac windows, two physical monitors with different scaling (the probe runs on one monitor).

## Drag and drop (roadmap #6)

**Windows to Mac, done on the host.** Every Mac window now has an OLE `IDropTarget` (`RegisterDragDrop`; it replaces `DragAcceptFiles`, which
stays as the fallback if OLE is unavailable). A drop from Explorer arrives with the pointer position, mapped into window-local runtime points
(the space mouse events use), through `InputCallbacks::on_files_dropped_at`. `tests/wsm_drop_target_tests.cpp` is a real round trip: `DoDragDrop`
with synthetic mouse input drags a `CF_HDROP` onto a compositor window; the test sees `DragEnter`, the copy effect, the path and the point (150, 90)
for a drop at client (150, 90).

`WindowStreamer::drop_files_at` then stages the files as before (in place on a shared Windows drive, `~/Windows/C/...`, else copied to
`~/Downloads/WSM` over ssh; one shared `stage_dropped_files`, pure helpers in `guest_drop.hpp`, tested by `wsm_guest_drop_tests`) and asks the guest-side
**dropper** to perform the drop at the screen point (window origin + local point). No dropper, or it fails: the app opens the files, exactly as
before (`open_dropped_files`, unchanged behaviour), and `logs\window-stream.log` says which.

**The dropper (`src/wsm-guest-agent/wsm_dropper.m`) is untested and not installed by anything**, because it needs the Mac. macOS has no API to deliver a
file drop into another app's window, so it makes a real drag: a near-invisible borderless window under the pointer starts an `NSDraggingSession`
with the file URLs, synthetic `CGEvent` mouse events move to the target, hover a moment and release. It needs a GUI session (the host runs it through
`launchctl asuser`) and the Accessibility grant `wsm_winshot` already requests. To try: build it in the guest (command in the file header) and drop a
file on any Mac window. Until then every drop opens the file.

**Mac to Windows (drag out): not implemented, design only.** The drag starts inside a streamed bitmap, so the host does not know a drag began. Needed:
(1) the guest helper reports the start of a drag (a global `leftMouseDragged` monitor plus a change of `NSPasteboardNameDrag` carrying file URLs);
(2) the host, which sees the mouse still down over its window, calls `DoDragDrop` with a `CF_HDROP` of staged copies: files on the `~/Windows` share
already exist on Windows, others are pulled with `scp` into a temp folder first (slow: start it at drag start, not at drop); (3) the host mouse-up
is mirrored to the guest so macOS ends its own drag. Risks: latency of staging large files, and a drop that lands on the same window.
