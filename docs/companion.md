# WSM Companion (Mac menu-bar app)

WSM Companion is a menu-bar app inside the macOS guest. It is the reverse of the "Running on the Mac" tray
section (docs/mac-apps-mirroring.md): it shows the **Windows** side from the Mac. It can:

- list the open Windows windows and bring one to the front on Windows;
- list the Start-menu apps WSM may launch, and launch one;
- open the Windows folders (Documents, Downloads, Desktop, the shared drives) in Finder, or with Option held,
  in Explorer on Windows;
- "Open on Windows" from Finder > Services, from the app menu, or with `wsmg open-on-windows <path>`;
- show a status panel with the Windows host name, the WSM version, the VM state and resources, the guest's
  own load, disk and uptime, and the installed guest payload version;
- **Settings**: the switches of `wsmg settings` (notifications, links, the app mirror, Companion itself) and
  its actions (restart helpers, check WSM), docs/wsm-menu.md;
- in the full-session account (`--session`): **Log Out and Go Back to Windows Apps** and **Log Out…**
  (docs/wsm-menu.md).

It needs no TCC grant. It never asks the host to run a program: every request goes to the host as data,
and the host checks it against its allowlist (below) before doing anything. On the Mac the only program it
runs is `~/bin/wsmg` (Settings), as the signed-in user.

| Piece | Where |
|---|---|
| App sources | `src/wsm-guest-agent/companion/WSMCompanion.m`, `Info.plist` |
| Build + sign | `companion/build-companion.sh`: clang + Cocoa; signed `com.wsm.companion` by `grants/wsm-sign-file.sh` (the WSM Dev Signing identity, else ad hoc) |
| Installed at | `~/Applications/WSM Companion.app` (a real copy at a stable path, published by `wsmg install`) |
| LaunchAgent | `companion/com.wsm.companion.plist` -> `~/Library/LaunchAgents/com.wsm.companion.plist`: Aqua only; KeepAlive only after a crash, so "Quit" stays quit until the next login or `wsmg companion open` |
| Guest C (tested on Linux) | `common/wsm_apps.c`: `wsm_hostwin_store`, `wsm_launch_put`, `wsm_open_on_windows`, `wsm_shared_root`; `tests/guest/test_apps.c` |
| Host model (tested) | `src/wsm-runtime/include/wsm/companion_model.hpp`; `tests/wsm_companion_tests.cpp` |
| CLI | `wsmg companion open\|quit\|status`, `wsmg open-on-windows <path>`, `wsmg launch-on-windows <kind> <target>` |
| Full-session copy | `wsmg session-menu install`: `/Library/Application Support/WSM/WSM Companion.app` + `/Library/LaunchAgents/com.wsm.companion-session.plist` (docs/wsm-menu.md) |

`wsmg agents disable companion` turns the LaunchAgent off. The app stays installed, and its Service still
works when the app is started by hand.

## Wire format

Both directions use the existing line channel (docs/guest-host-protocol.md).

### host -> guest: `W <base64(json)>`

The host sends W through `send_guest_command(line, companion::kMaxWLine)`. The size limit is 61440 bytes for
the whole line and 45 KiB for the JSON. `Hub::update()` returns the line only when the document has changed,
or after `Hub::reconnected()` because the guest may have lost its copy. The pump validates the payload (a
JSON object with `"v":1`, at most 60 KiB) and writes it atomically to `<support>/host-windows.json`. The
Companion reads that file every time its menu opens.

```json
{"v":1,
 "host":{"name":"DESKTOP-WSM","wsm_version":"0.2.6","vm_state":"running",
         "cpus":16,"ram_mb":32768,"guest_cpus":6,"guest_ram_mb":8192},
 "folders":{"documents":"/Users/wsm/Windows/C/Users/me/Documents",
            "downloads":"/Users/wsm/Windows/C/Users/me/Downloads",
            "desktop":"/Users/wsm/Windows/C/Users/me/Desktop",
            "mac_outbox":"/Users/wsm/Windows/C/Users/me/Downloads/From Mac"},
 "windows":[{"id":"w4660","app":"8f0c...","title":"notes.txt - Notepad"}],
 "apps":[{"id":"8f0c2a7d1e3b4c59","name":"Notepad","running":true}],
 "truncated":true}
```

- `id` (app) is `app_id_for(launch target)`: FNV-1a 64 of the lower-cased `.lnk` path or AUMID, written as
  16 hex digits. The launch target itself is **never** sent to the Mac.
- `id` (window) is `"w" + HWND` in decimal. The HWND is only looked up on the host.
- `folders` are guest paths through the `~/Windows/<drive>` share (`folders_for` / `windows_to_guest_path`).
  `share_root` must be the guest user's real `$HOME/Windows`, because the guest sends `realpath()` results.
- Titles are clipped to 160 bytes and names to 128. Windows come first, then apps; whatever does not fit is
  left out, and `"truncated":true` says so.

### guest -> host: `L <base64(json)>`

`{"v":1,"kind":"app|window|file|folder|url","target":"..."}`

The Mac side writes the line with `wsm_launch_put`, the same function behind the menu, the Service and
`wsmg launch-on-windows`. It goes through the outbox spool and expires after 2 minutes. The guest
pre-checks each request:

- `file` and `folder` must `realpath()` strictly inside the share root, and the type must match. The
  resolved path is what gets sent.
- `url` must use http, https, mailto or tel, at most 2048 bytes.
- `app` and `window` must be printable ids of at most 512 bytes.

The guest checks are only for usability. **Only the host's check counts.**

`open-on-windows <path>`: a file or folder already inside the share is sent as it is. Any other regular file
is first copied into `folders.mac_outbox`, under a free name ("a (2).txt"), and that copy is sent. A folder
outside the share is refused. The Service accepts at most 20 items per invocation.

## Security rules (host)

An L line comes from inside the VM, so it is untrusted input, as if from another user on the network.
`companion::check_launch` and `Hub::on_launch` allow only the following:

| kind | allowed when | host action |
|---|---|---|
| `app` | the id is in the **last W this host sent**. It resolves to the registered Start-menu shortcut or AUMID it stands for | `ShellExecuteW(open, <lnk>)` / `IApplicationActivationManager` |
| `window` | the id is in the last W and still has an HWND | `SetForegroundWindow` (restore if minimized) |
| `file` | the path maps (`guest_to_windows_path`) to a **shared** drive letter, every path part is a valid Windows name (no `..`, `.`, `:` streams, `<>"\|?*`, control characters, trailing dot or space, device names such as CON or LPT1), it is not a bare drive, and the extension is not on the executable/shortcut denylist (`executable_extension`: exe, bat, cmd, ps1, msi, lnk, url, hta, js, vbs, reg, iso, vhd, ...) | `ShellExecuteW(open, <path>)` with the user's default app |
| `folder` | as for `file`, minus the extension rule | `ShellExecuteW(explore, <path>)` |
| `url` | `lk::check_url`: http, https, mailto, tel only (no `file:`, `ms-settings:`, `search-ms:`, ...) | `ShellExecuteW(open, <url>)` |

The host also enforces these rules:

- No command lines, arguments, working directories or verbs ever come from the Mac. Unknown kinds,
  `"v"` other than 1, bad base64 or JSON, an empty target, a target over 4096 bytes or one with control
  characters are all refused.
- **Rate limit:** at most 10 allowed requests per rolling minute (`LaunchGate`). The rest are dropped as
  "rate limited".
- **Final-path recheck (Windows code, not in the pure model):** open the file with `CreateFileW(..., 0,
  FILE_FLAG_BACKUP_SEMANTICS)` and run `GetFinalPathNameByHandleW`. Apply `executable_extension` again to
  the final path, and check that it is still on a shared drive. A symlink or junction on the share must not
  turn `report.txt` into `C:\Windows\System32\...exe`.
- `Mark-of-the-Web`: files copied from the Mac into `From Mac` are not marked. Windows SmartScreen therefore
  does not see them as downloads. That is one more reason the extension denylist covers executables and
  scripts.
- **Log:** `Hub::log_json()` keeps the last 50 decisions as `{at, kind, outcome}`, without targets (paths
  and URLs are private).

## Daemon endpoints

The routes are `companion::handle_api(method, path, hub, send)`. In wsmd, `send` queues the line in
`guestint::Integration`, whose sender thread delivers it with `send_guest_command(l, companion::kMaxWLine)`.

| Method + path | Response |
|---|---|
| `GET /api/companion/snapshot` | the W document as the Mac sees it (launch targets stay out) |
| `POST /api/companion/push` | resends W now: `{"ok":true}`, or 503 `{"ok":false}` when the Mac is not connected |
| `GET /api/companion/log` | `{"now_ms":<ms>,"log":[{"at":<ms>,"kind":"url","outcome":"allowed\|<reason>"}]}` (`at` and `now_ms` use the same monotonic clock) |

Wrong methods get 405. `stub_snapshot()` feeds the Manager page without Windows APIs.

### Windows side (`src/wsm-runtime/src/companion_host.{hpp,cpp}`)

`SnapshotBuilder::build()` gathers:
- apps: the Start-menu `.lnk` files under `FOLDERID_Programs` and `FOLDERID_CommonPrograms` (deduplicated by
  name; Uninstall, Readme, Help and similar shortcuts skipped; at most 400), with their targets read
  through `IShellLinkW`, then Store apps: the `shell:AppsFolder` entries whose AUMID is a packaged app's
  (`<family>!<app>`, checked by `packaged_aumid_valid`); a shortcut of the same name wins. This scan is
  cached for 60 s;
- running state: each process's image path (`QueryFullProcessImageNameW`) matched to a shortcut target,
  or its package family (`GetPackageFamilyName`) matched to a Store app;
- windows: `EnumWindows` filtered like the taskbar (visible, unowned, not a tool window, not cloaked, has a
  title), without wsmd's own windows (the Mac apps), front to back, at most 200;
- folders: `FOLDERID_Documents`, `Downloads` and `Desktop`, mapped under `~/Windows`;
- host info: computer name, WSM version, VM state, CPU count, RAM, and the VM's configured CPUs and RAM.

`perform()` runs an allowed decision on its own thread:

| Kind | Action |
|---|---|
| app | a Store app: `IApplicationActivationManager::ActivateApplication(aumid)`; otherwise `ShellExecuteExW(open)` on the `.lnk` this host listed |
| window | restore if minimized, then `SetForegroundWindow` (falls back to `SwitchToThisWindow`) |
| file / folder | open the path with `FILE_FLAG_BACKUP_SEMANTICS`, take `GetFinalPathNameByHandleW` (links and junctions followed), refuse UNC, a drive that is not shared, the wrong kind, or a program extension; then `open` (file) or `explore` (folder) |
| url | re-check the URL, then `open` |

### wsmd wiring

`guestint::Integration` (see docs/mac-apps-mirroring.md) holds the hub. In wsmd:
- `L` lines go to `Integration::on_guest_event`; an allowed decision goes to `companion_host::perform` on a
  detached thread, with the drives shared at that moment;
- every 5 s while connected, a snapshot is built and `set_snapshot()` queues `W` when it changed (and once
  after each reconnect);
- the shared drives (`set_share`) follow `POST /api/share`, removable drives, and whether the WebDAV server
  started;
- `/api/companion/*` is routed to `Integration::handle_api`.

The companion is off when `<install>\runtime\config\companion-off` exists (checked at wsmd start): no `W`
is sent, every `L` is refused, and `/api/companion/*` returns 503.

## Not verified (needs a Mac or Windows)

The following have not been compiled or run:

- the ObjC app (menu, Service registration through `pbs -update`, status panel);
- the Windows-side snapshot builder, the actions and the wsmd wiring (MinGW syntax-only compile only; not
  built with MSVC or run).

The pure parts are covered by tests: path mapping, the allowlist, W sizing, the rate limit, the endpoints,
`wsm_launch_put`, `wsm_open_on_windows` and `wsm_hostwin_store`.

### First run on the Mac

1. Run `wsmg install`, then `wsmg companion status`.
2. Check that the menu-bar icon appears.
3. In Finder, right-click a file and check that Services (or Quick Actions) lists "Open on Windows". If
   it does not, run `/System/Library/CoreServices/pbs -update` and log out and back in.
4. Run `wsmg open-on-windows ~/Desktop/test.txt`. The file should appear in Windows `Downloads\From Mac`.
