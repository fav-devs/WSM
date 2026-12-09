# Window resize: Mac <-> Windows (rootless mode)

## Symptom
Green traffic light (WSM fullscreen) or Windows Snap/Maximize left the Mac window at another size than the
Windows window: black bars around the picture, or a Mac window shrunk to 220 pt after leaving fullscreen.
Evidence (live guest, installed build): `media/window-resize/before-green-fullscreen*.png`,
`before-normal.png`, `before-maximize.png`.

## Root causes (measured with `GET http://127.0.0.1:17421/api/stream/windows` + window rects)
1. **Open-loop Mac resize.** `WindowStreamer::drag_place` (the Mac window is sized with pointer edge drags, no
   Accessibility needed) planned all four edge drags from one early reading. One stolen/partial drag left the window
   at a size nobody asked for: after the green button Safari ended 1920x1006 at y=74 instead of 1920x1049 at y=31
   (Windows window 1920x1080 -> 74 pt black band), and restoring left it 1235x220.
2. **Snap by dragging the title bar was never sent to the Mac**: `WM_SIZE` arrives while the modal move loop runs
   (`in_move`) and was suppressed; `WM_EXITSIZEMOVE` only handled edge drags.
3. **Mac -> Windows fought Windows -> Mac**: every geometry update from the Mac `SetWindowPos`-ed the Windows window
   back to the Mac size, undoing a Snap/Maximize the Mac had not caught up with (or could not follow: min/max size).

## How the Mac window is resized without Accessibility
Existing mechanism, kept: QMP pointer events press the window's edge (1 pt inside) and drag it (`edge_drag`).
`wsm_winshot` reports `ax=denied`; the Accessibility grant would allow `AXSize`/`AXPosition`, but it cannot be given
unattended (SIP: `TCC.db` is read-only even for root; only an MDM PPPC profile or a click in System Settings >
Privacy > Accessibility grants it). Not needed for this fix. If it is ever granted, `AXUIElementSetAttributeValue`
on the window would replace the drags; the logic below (limits, loop guard) stays the same.

## Fix
`src/wsm-compositor/include/wsm/window_sync.hpp` (pure, unit tested: `tests/wsm_window_sync_tests.cpp`):
- `EdgePlanner`: closed loop. Drag **one** edge, wait until the window stops moving, re-measure, plan again. Edges
  that grow first, then shrinking ones. An edge that did not move after two drags is at the app's min/max (or the
  screen edge): blocked, limit learned (`learn_limits`), bounded to 12 drags. `drag_place` logs
  `place <wid>: want ... got ... after N drags` to `logs\window-stream.log`.
- `SizeSync`: loop guard. A size we asked for / applied is an echo and is ignored for 1.2 s; a size the Mac refused
  is not asked again for 5 s; four direction flips in 2.5 s make Windows (the side the user operates) win for 3 s.
- `centered_placement`, `track_limits`: letterbox and Windows min/max track size.

`compositor.cpp`:
- **Windows -> Mac**: `WM_SIZE` (Snap, Maximize, Win+arrows, FancyZones), `WM_EXITSIZEMOVE` (snap by dragging the
  title bar), edge drags (existing live path) -> `WindowActionKind::Resize` -> runtime `request_place` (debounced
  150 ms, final size wins). Sizes are `client px / ui_scale` = runtime points, so monitor DPI does not matter;
  `WM_DPICHANGED` ignores Windows' suggested rectangle (it would be read as a user resize).
- **Mac -> Windows**: the Windows window follows the Mac window (zoom, app resize, Stage Manager) **unless** it is
  maximized or was sized by Windows in the last 2.5 s; then the Mac is asked to fit it instead (no `SetWindowPos`,
  so Snap is not undone). If the Mac still differs after 2.5 s it is at its min/max: the limits are remembered and
  exposed via `WM_GETMINMAXINFO` (Windows min/max track size); a maximized window shows the Mac window 1:1 centered on
  black (`letterbox`), a normal one shrinks to the Mac size.
- **Green button**: unchanged semantics (#150): Windows fullscreen on the monitor, Mac window sized to the runtime
  screen below the menu bar (now reliably, see 1.). If the Mac refuses, the picture is aspect-fitted (existing).
  macOS native fullscreen (own Space) is still detected and left (`leave_native_fullscreen`, Control+Command+F).
- Per-window capture (`wsm_winshot`) needs nothing: a size change already forces a whole frame (`FULL`/size change in
  the protocol), so slots follow resizes without stale frames.

## Multi-monitor / mixed DPI
Geometry is runtime points <-> Windows pixels via the global UI scale; fullscreen uses the monitor of the window
(`MonitorFromWindow`). The window-to-monitor mapping is unchanged; DPI changes no longer resize anything.

## Test / verify
Unit: `wsm_window_sync_tests` (planner convergence incl. inaccurate drags, min/max, bounded rounds; loop guard,
oscillation, refusal; letterbox; track limits). Live: after installing the build, press the green button on a
Safari window and check `logs\window-stream.log` for `place ...` lines and that no black bars remain; Snap
(Win+Left/Right, drag to a screen edge), Maximize (title bar double click is passed to the app; use Win+Up).
Not verified live in this change: the new build was not installed (the installed binaries were not replaced).
