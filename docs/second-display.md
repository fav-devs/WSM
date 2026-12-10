# Second Mac display

Status: **pure logic, settings, QEMU argument plumbing and the plan are in; the second reader and window are not written, and nothing
was booted.** The VM must not be restarted to test, so this is a ready test plan, not a result.

> Head 1 is now also used by window mode's canvas display ([canvas-display.md](canvas-display.md), off by default), which has a reader for it
> (`make_vnc_source(5916)` / `make_screendump_source(head 1)` in `canvas_display.cpp`). The `-global reims-graphics-pci.displays=2` below was
> dropped from `sd::extra_args`: reims-ctl creates the device with `displays=4,connected=1` and that device line shadowed the `-global`
> ([step-b-canvas-display.md](step-b-canvas-display.md) section 1). Only `-vnc 127.0.0.1:16,display=gfx,head=1` is added, once, when either
> setting wants it.

## What the device offers (read from the installed QEMU)

`qemu-system-x86_64 -device reims-graphics-pci,help` lists `displays=<uint32>` (default 1) and `resolution=<str>` (one value).
QEMU's `-vnc` accepts `head=N` (checked: `-vnc 127.0.0.1:77,head=1` parses; `display=` names the device id `gfx`).
reims-ctl creates the device itself from `vm.toml` (`graphics = "reims-vgpu"`, `[display] resolution`), so `displays` is set with
`-global reims-graphics-pci.displays=2`, which QEMU applies as a default property of the device. Whether reims-ctl's device-creation
line or the driver in macOS honours a second head is **not known**: that is the first thing the test plan answers.

## What is implemented

| Piece | Where |
|---|---|
| Setting, default off, file `runtime\config\second-display.json`, `GET/POST /api/settings/second-display` (answers `restart_needed`) | `second_display.hpp`, `notify_api.hpp` |
| Extra QEMU args `-global reims-graphics-pci.displays=2 -vnc 127.0.0.1:16,display=gfx,head=1` added to vm.toml's extra args **only at VM start** and only when enabled (`RuntimeHost::apply_profile`; when off the condition and the string are exactly as before) | `runtime_host.cpp` |
| Monitor choice for head 1 (explicit, else the monitor right of head 0's, else any other; none with one monitor) | `sd::pick_monitor` |
| Pointer mapping: window point -> head-local pixel; per-head absolute axes (`input-send-event` with `head`), or one global range over both heads | `sd::window_to_head`, `abs_per_head`, `abs_global` |
| Head sizes (head 1 = own size or head 0's) | `sd::heads_for` |
| Manager switch (Devices > Second Mac display, experimental) | `src/wsm-manager-winui/Pages/DevicesPage.xaml(.cs)` |
| Unit tests | `wsm_second_display_tests` |

## What is left (host side)

1. **Second VNC reader.** `WindowStreamer::vnc_loop` connects to port 5915 (`kVncPort`) and fills `fb_`, `fb_w_`, `fb_h_`. Make the
   loop a small class parameterised by port and output buffer; instantiate a second one for port 5916 (`sd::kVncPortHead1`) only when
   the setting is on and the first reader reports the daemon started with the second head (vm.toml has `head=1`). It must not feed the
   per-window capture path (`frames_by_win_`): head 1 is a plain framebuffer for the Desktop window.
2. **Second Desktop window.** `DesktopWindow` (`desktop_window.cpp`) shows head 0 on a chosen monitor. Create a second instance bound
   to the second reader, placed with `pick_monitor` using `desktop_layout.hpp`'s monitor list, borderless full-screen like head 0.
   Closing either window closes both (one Desktop session). Ctrl+Alt+Win (release hotkey) applies to both.
3. **Pointer routing.** Each window converts client coordinates with `window_to_head` and sends `input-send-event` (QMP socket
   `wsm-in.sock`) with `head: N`. If the guest's tablet ignores `head`, fall back to `abs_global` on head 0, which assumes head 1 is
   positioned to the right of head 0 in macOS (System Settings > Displays > Arrange). Keyboard goes to whichever window has focus.
4. **Resolution per head.** `resolution=` is a single value (head 0 only). Head 1 starts at the same size; to change it, set the mode inside
   macOS (a helper `displayplacer`-style command over ssh using `Settings.width/height`). Not written.
5. **Arrangement.** After boot, one ssh command arranges head 1 to the right of head 0 so `abs_global` is valid.

## Test plan (needs a VM restart; do it only when the owner agrees)

Preconditions: macOS shut down cleanly; a second monitor attached; note the current `vm.toml` (copy it).
1. Manager > Devices > Second Mac display on (or `curl -H "Authorization: Bearer <%LOCALAPPDATA%\WSM\api-token>" -X POST 127.0.0.1:17421/api/settings/second-display -d '{"enabled":true}'`).
   Check `runtime\reims-ctl\vms\wsm-default\vm.toml` now has `-global reims-graphics-pci.displays=2` and `...:16,display=gfx,head=1`
   after the next start (the args are written at start, not on save).
2. Start macOS. In `runtime\reims-ctl\vms\wsm-default` find QEMU's command line (`Get-CimInstance Win32_Process` for
   `qemu-system-x86_64.exe`). Expect no `Invalid parameter` exit; if QEMU exits, `-global` did not take: capture the message and stop.
3. `netstat -ano | findstr 5916`: QEMU listens. Connect any VNC viewer to 127.0.0.1:5916 (head 1) and :5915 (head 0): head 1 should show
   a distinct, non-black desktop once macOS has two displays.
4. In macOS: System Settings > Displays shows two displays? If one, the driver (or reims) ignores `displays=2`: stop; record in this file.
5. If two: arrange right of the main one; click in the VNC viewer on head 1 and see which pointer position the guest gets. QMP check:
   `{"execute":"input-send-event","arguments":{"head":1,"events":[{"type":"abs","data":{"axis":"x","value":16383}},{"type":"abs","data":{"axis":"y","value":16383}}]}}`
   on `wsm-in.sock`: does the Mac pointer land mid-screen on head 1, or on head 0? This decides `abs_per_head` vs `abs_global`.
6. Rollback: Settings off, shut macOS down, start; confirm `head=1` is gone from `vm.toml` (it is rewritten at start).

Risks: a macOS driver that supports only one head makes `displays=2` useless; a second head costs GPU memory and VNC bandwidth (a
second 1080p reader at the existing 16 ms refresh); `-global` on a property reims-ctl also sets could be overridden.
