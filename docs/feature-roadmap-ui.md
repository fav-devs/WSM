# Manager feature roadmap (UI v2)

> The Manager is now the native WinUI 3 app (`src/wsm-manager-winui`) only; the web Manager this page was written
> for (`src/wsm-manager`, `tools/ui-mock` flows) was removed. The features and daemon contracts below carry over
> unchanged; where each one is in the WinUI app: [webview-removal-parity.md](webview-removal-parity.md). Design
> rules: [ui-winui.md](ui-winui.md).

Branch `feature/ui-v2`. The Manager keeps the flat Windows 11 look (no glass). This page says what each new
entry is wired to, and the contract for the ones that need daemon work. "Real" means the page calls an endpoint
that exists in `wsmd.cpp` on `feature/integration`; it has been run only against the mock harness, not the live
daemon.

| # | Feature | Where | Status |
|---|---|---|---|
| 1 | Mac Files card | Files | **Real** (`feature/shell-integration`): `GET /api/files/status`, `POST /api/files/{open,start,stop}` (start/stop run `wsmfs.exe mount` / `unmount`; start needs macOS already running and never starts it), counters shown. Path copy and the Windows drives toggle (`/api/share`) as before. |
| 2 | Desktop mode | Desktop, header button | Real: `GET/POST /api/desktop`, `POST /api/settings/desktop-hotkey`. |
| 3 | Performance | Performance | Real: macOS memory and uptime, cores, GPU, open apps (`/api/vm/status`, `/api/windows`), host memory (`/api/system`), Sleep when idle (`/api/settings/idle-shutdown`), memory and cores (`/api/settings/resources`). Soon: WSM's Windows CPU use, idle delay. |
| 4 | Terminal | Developer | **Real**: `POST /api/terminal/open` opens Windows Terminal (`wt.exe`, else PowerShell) on `ssh wsm`, or the same connection spelled out when `~/.ssh/config` has no `wsm` alias. Copy `ssh wsm` as before. |
| 5 | Developer tools | Developer | **Real, read-only**: `GET /api/dev/status` (Xcode path and version, Command Line Tools, simulators, signing identities by hash and name) read over ssh in one round trip, only while macOS is already Running; cached 60 s; `POST /api/dev/refresh`. With the Mac off the page says so and keeps the last report. No install or launch actions. |
| 6 | Clipboard and drag and drop | Settings | Drop to install as before. **Clipboard status is real**: `GET /api/clipboard` reports when text last crossed in each direction. |
| 7 | Snapshots and backups | Snapshots | Coming soon, spec below. |
| 8 | Diagnostics | Settings | Save logs (`/api/diagnostics/export`) and Copy bug report details (assembled in the page) are real. |
| 9 | Notifications and Links | Settings | Real switch, per-app rules, test button, link rules editor (`/api/settings/notifications`, `/api/settings/links`, `/api/notify/test`, `/api/open-url`); see `docs/notifications.md`. Run only against the mock plus unit tests. |
| 10 | Command palette | Ctrl+K, sidebar Search | Real, client side. New entries: Open Mac files folder, Open Windows Terminal, Check developer tools, Start / Stop Mac file provider. |
| 11 | Host resource usage | Performance | **Real**: `GET/POST /api/settings/host-usage` (see `host-resources.md`). |
| 12 | Keyboard shortcuts | Settings | **Real**: `GET/POST /api/settings/hotkeys` (see `hotkeys.md`). |
| 13 | Windows integration | Settings | **Real, all off by default**: taskbar previews drawn by WSM, microphone card, sharper scaling (see `shell-integration.md`, `audio.md`). |

## Resource profiles

`feature/resource-profiles` is merged in `feature/all`. Its Manager UI now sits under Performance, Allocation
(`#profiles-group`: switch, lean and desktop steppers, limits), the sidebar shows the active profile, and opening
the Mac desktop asks before restarting macOS (`409 restart_required`, then `restart_for_profile`). Picture
sharpness (`filter`) is a Desktop section setting (Mac page). Both were ported from that branch into the v2 layout and run only
against the mock.

## Differences found in the daemon (read from `wsmd.cpp`, `desktop_api.hpp`)

- `POST /api/desktop` resets any field you leave out to its default, so the page sends the whole configuration every
  time. The real answer is `{ok, state}`; `GET` returns `monitors` as a count, not a list, so the monitor picker offers
  "Monitor under the pointer" and "Monitor 1..N".
- The daemon keeps no "last chosen" desktop settings except from the last explicit `open`, so while the desktop is
  closed the page stores choices in `localStorage` and sends them with the next Open. The tray and hotkey reopen with
  the daemon's last explicit `open`.
- There is no rebindable release hotkey (it is fixed at Ctrl+Alt+Win) and no resolution list; the page shows both
  as read-only.
- `idle-shutdown` is a marker file and the delay is a constant in `wsmd.cpp` (7 minutes after the runtime pauses);
  the previous UI text said 10 minutes. The page no longer states a number.
- `vm/status` returns `uptime_ms` as 0 on the installed build (the installed panel shows "–"); the page shows "–" then.
- (Since `feature/shell-integration`: Xcode state, signing identities, clipboard sync and `wsmfs` status have endpoints. Host CPU use of `wsmd.exe` is still not reported; QEMU's is, in `GET /api/settings/host-usage` as `qemu_cpu_cores`.)

## Proposed contracts (daemon work, not done here)

All JSON, local only, same conventions as the existing endpoints. The page already probes `GET /api/files/status`
and enables Files controls when it answers `{running:boolean}`.

- Files: `GET /api/files/status` -> `{running, path, counters?}`; `POST /api/files/{start|stop|open}` -> `{ok, error?}`.
  `open` runs Explorer on the sync root; `start` spawns `wsmfs mount` detached; `stop` calls `wsmfs unmount`.
- Performance: `GET /api/perf` -> `{host:{wsm_cpu_pct, qemu_cpu_pct, wsmd_cpu_pct, qemu_rss_mb, wsmd_rss_mb}, guest:{load1, load5}}`.
  Sample with `GetProcessTimes` per process; guest load over SSH `uptime`, cached for 5 s.
- Idle: `POST /api/settings/idle-timeout` body minutes (1 to 120), stored beside the `idle-shutdown` marker.
- Terminal: `POST /api/terminal/open` starts `wt.exe ssh wsm`, falling back to `powershell -NoExit ssh wsm`.
- Developer tools: `GET /api/dev/status` -> `{xcode:{installed,version,path}, clt:{installed,version}, simulators:[...]}`;
  `POST /api/dev/clt/install`; `POST /api/dev/simulator/launch`; `GET /api/dev/identities` -> `security find-identity -v -p codesigning`
  over SSH, parsed to `[{hash,name}]`. Never return key material.
- Clipboard: `GET /api/clipboard` -> `{shared:boolean, last_sync_ms}`; the toggle belongs with the guest agent.
- Snapshots: `GET /api/snapshots` -> `[{id,name,created,size_mb,note}]`; `POST /api/snapshots` `{name}` (requires macOS shut
  down, copies the qcow2 with `qemu-img snapshot -c` or an external overlay); `POST /api/snapshots/{id}/restore` (confirms,
  stops macOS first); `DELETE`. Show free space before taking one and refuse below 20 GB. Backups: `POST /api/backups/run`,
  schedule stored in `runtime\config`.
- Notifications: a guest helper (LaunchAgent) watches the macOS notification database and posts `{app,title,body}` to
  `POST /api/notify` on the host; the daemon raises a Windows toast through the Toast API with the Mac app's icon.
  `GET/POST /api/settings/notifications` `on|off`. Off by default; per-app mute list later.

## Command palette

Ctrl+K anywhere in the Manager (or the Search button). Items: go to each page, Open Mac desktop or Back to app
windows, Install app, Sleep or Wake, Shut down, Check for updates, Copy SSH command, Copy bug report details, Save
logs, Copy Mac Files path, and Open for each installed app. Arrow keys move, Enter runs, Esc closes. It is a modal
`<dialog>` with a combobox and listbox, so screen readers announce the active result.
