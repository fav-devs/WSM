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
