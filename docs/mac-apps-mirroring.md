# Running Mac apps on Windows

Windows can see every app running on the Mac, including the ones without a window (menu-bar apps,
background agents). From Windows it can bring an app to the front, hide it or quit it. It can also see
the menu bar of the frontmost Mac app.

| Piece | Where | Tested |
|---|---|---|
| Guest helper `wsm_apps` (`list`, `menubar [--pid N]`, `watch`, `check`, `activate\|hide\|unhide\|quit <bundle>`) | `src/wsm-guest-agent/wsm_apps.m` (ObjC: NSWorkspace, Accessibility) | needs a Mac |
| JSON, change detection, badge parsing, command spool | `src/wsm-guest-agent/common/wsm_apps.c` | `tests/guest/test_apps.c` |
| LaunchAgent `com.wsm.apps` (`wsm_apps watch`, Aqua session) | `src/wsm-guest-agent/com.wsm.apps.plist` | plist lint |
| `wsmg apps [--watch]`, `wsmg menubar` | `src/wsm-guest/wsmg/wsmg` | `tests/guest/test-wsmg.sh` |
| Host model, tray section, taskbar entries, endpoints | `src/wsm-runtime/include/wsm/mac_apps_model.hpp` | `tests/wsm_mac_apps_tests.cpp` |

## Why a LaunchAgent

`pump` runs as a child of the host's ssh session. Processes in that context are not allowed to activate
or hide apps, and they do not get the Accessibility (TCC) grant. `wsm_apps watch` runs in the user's Aqua
session instead:

- it watches NSWorkspace (launch, terminate, activate, hide, unhide, Space change);
- it re-reads the app list every 2 s, and at once after a workspace event. While no host is listening
  (`host-seen` stale) it re-reads every 15 s only;
- it reads badges (`lsappinfo info -only StatusLabel`) every 10 s;
- it queues `A`/`M` into the outbox only when the snapshot changes;
- it runs the commands that `pump` spooled to `<support>/apps-cmd/`;
- it touches `<support>/apps-agent.alive` every few seconds.

If the agent has not been alive for 15 s, `ACTIVATE` falls back to `open -g -b <bundle>`, started
detached by pump. `HIDE` and `QUIT` wait for the agent, at most 30 s, after which they are dropped.

The menu bar needs the Accessibility grant for `~/bin/wsm_apps` (`wsmg grants` adds it; `wsm_apps check`
reports it). Without the grant, `M` carries only the app's name, `"ax":false` and no items.

## Wire format

These lines are printed by `pump`. The reporter passes them through, and the host's watch loop hands any
`A` line longer than 5 characters to `on_guest_event`. `A 0` / `A 1` stay the Setup Assistant flag. See
[guest-host-protocol.md](guest-host-protocol.md).

### `A <base64(json)>`: running apps

```json
{"v":1,"apps":[
  {"bundle":"com.apple.Safari","name":"Safari","pid":501,"policy":"regular","hidden":false,"active":true,
   "windows":2,"badge":"","icon":"/Users/wsm/Library/Caches/WSM/app-icons/com.apple.Safari.png",
   "path":"/Applications/Safari.app"}]}
```

- `policy` is `regular` (Dock app), `accessory` (menu-bar app) or `prohibited` (background). XPC services
  and Apple's own prohibited agents are left out.
- `windows` counts the app's normal on-screen windows on any Space, minimized ones included.
- `badge` is the Dock badge text ("3", "•"), or empty.
- `icon` is a 64 px PNG cached by bundle id. The host fetches it with `copy_from_guest` and caches it too.
- Order: by policy, then name (case-insensitive), then bundle id, then pid. That makes the JSON canonical,
  so "changed" means a real change.
- The line is sent on change only. The same snapshot is sent again every 5 minutes, after `APPS_SYNC`,
  and when the host reappears (`host-seen` turns fresh). Queueing an `A` deletes any older pending `A`.
  The time to live is 10 min. The host accepts at most 512 apps and 1 MiB per line, and clips text to 256 bytes.

### `M <base64(json)>`: the frontmost app's menu bar

```json
{"v":1,"bundle":"com.apple.Safari","name":"Safari","pid":501,"ax":true,
 "items":[{"title":"File","enabled":true,"items":[
   {"title":"New Window","enabled":true,"key":"N","mods":1},
   {"title":"","enabled":false,"separator":true}]}],
 "truncated":false}
```

- `mods` bits: 1 Command, 2 Shift, 4 Option, 8 Control.
- Menus are read 3 levels deep, 400 items at most; `"truncated":true` says the cap was hit.
- The menu is re-read with the app list (every 2 s, at once when the frontmost app changes), and the
  line is sent only when it changed. The time to live is 1 min.

### Host -> guest

These commands go through `send_guest_command`:

| Command | Effect |
|---|---|
| `ACTIVATE <bundle>` | unhide and bring to the front (`NSRunningApplication activateWithOptions:`) |
| `HIDE <bundle>` | hide |
| `QUIT <bundle>` | `terminate` (polite; the app may ask to save). Refused for the system UI (`wsm_bundle_quit_protected`) |
| `APPS_SYNC` | send `A` and `M` now, even when unchanged. The host sends this after reconnecting |

`<bundle>` must match `[A-Za-z0-9._-]{1,255}` and must not start with `.` or `-`. The guest validates it as well. `macapps::command_line()`
builds a command only from a valid bundle id, and returns "" for `QUIT` of a protected one.

## Host side (`wsm::runtime::macapps`)

### Model

- `Model::on_line('A'|'M', b64, now)` parses the snapshot and keeps the last one.
- `set_host_windows({bundle, wid})` records which Mac apps already have windows streamed to Windows.
- `known(now)` is false when no `A` line has arrived for 15 minutes, or after `clear()` (call that on
  disconnect).
- `sorted()` orders the apps for display.

### Tray: "Running on the Mac"

`tray_section(model, now)` returns the menu items to insert into the tray menu:

- a "Running on the Mac" group (Dock apps);
- an "In the Mac menu bar" group (accessory apps);
- a "Background (N)" submenu.

Each app item's label includes its badge and "(hidden)" where that applies. Left click activates the
app. The right-click `context` list has Show, Hide (Dock apps that are not hidden) and Quit (left out
for protected apps).

The ids are `kTrayBase (0x4000) + index*4 + action`. Keep `TraySection::bundles` until the menu closes,
then map the clicked id with `decode_tray_id()` and send `command_line(verb, bundle)`. With no fresh
`A`, the section is a single disabled "Running on the Mac: not connected" item.

`TrayIcon` (`tray_icon.hpp`) renders it after "Open WSM": the group headers as grayed items, a click on an
app activates it, "Background (N)" is a submenu of per-app submenus, and the right-click actions (Show,
Hide, Quit) of the visible apps are collected in a "Hide or quit a Mac app" submenu (a Win32 popup menu
has no per-item right click).

A Mac app's downloads show as a progress bar on its windows' taskbar buttons: [taskbar-progress.md](taskbar-progress.md).

### Taskbar: one "Mac apps" button with a jump list

Mac apps that have windows on Windows already get their own taskbar buttons (per-window AppUserModelID,
`set_window_identity`). Windowless apps (menu-bar apps, apps with every window closed) have no button.
`src/wsm-runtime/src/mac_apps_taskbar.{hpp,cpp}` (`MacAppsTaskbar`) adds one for them:

1. A top-level window of wsmd's, parked off screen and kept minimized, with its own AppUserModelID
   `WSM.MacApps` (`PKEY_AppUserModel_ID` on the window, `PKEY_AppUserModel_PreventPinning` set) and
   `wsm.ico`. It is shown while `taskbar_button_wanted(entries)` (some entry is not "Open in windows").
   "Close window" hides it until wsmd restarts; `<install>\runtime\config\mac-taskbar-off` turns it off.
2. Clicking the button pops up the tray's "Running on the Mac" menu at the pointer (the same
   `TrayIcon::append_mac_apps`, decoded with `decode_tray_id`). The window is never restored.
3. Its jump list (`ICustomDestinationList`, `SetAppID(L"WSM.MacApps")`) has one category per
   `TaskbarEntry::category` ("Running on the Mac", "In the Mac menu bar", "Open in windows"). Each entry
   is an `IShellLinkW`:
   - path `wsmlaunch.exe`, a GUI program, so no console flashes;
   - arguments `--mac-app activate <bundle>`;
   - icon `<install>\runtime\apps\icons\<bundle>.ico`, or `wsm.ico`;
   - title `PKEY_Title`.

   Entries the user removed are left out (`without_removed`). When "Show recently opened items in Jump
   Lists" is off, custom categories are refused, and the entries become tasks. `JumpListThrottle` commits
   a changed list at most every 5 s (committing is slow and Explorer rate-limits it). The list is deleted
   when wsmd stops.
4. `wsmlaunch.exe --mac-app activate|hide|quit <bundle>` posts `/api/mac/apps/<verb>` and shows a dialog
   on failure. The console equivalent is `wsm mac-app list [--json] | activate|hide|quit <bundle> | sync`
   (`macapps::cli_command`, tested).

### Dock badges on taskbar buttons

A Mac app's Dock badge (the `badge` field of `A`) appears over its windows' taskbar buttons
(`ITaskbarList3::SetOverlayIcon`):
- `badge_overlay_text` shortens it: counts as they are up to 99, then `99+`; any other text as its first
  character, or `•` when that character is not ASCII.
- `BadgeTracker` (in `Integration::badge_changes`) compares each window's overlay with the last one applied,
  so only changes reach the compositor. Every badge goes when the app list is stale or the Mac disconnects.
- `RootlessCompositor::set_window_badge` draws a red disc with the text at the small-icon size for the
  window's DPI, and puts it back after `TaskbarButtonCreated` (Explorer restarted, the button was rebuilt).
- The screen-reader text is "Mail: 3 new", or "Slack: badge" for text badges.

### Manager: "Running" page

The web Manager has a **Running** page (`#running`, `src/wsm-manager/app.js` `refreshRunning`). It lists the
same apps from `GET /api/mac/apps` every 3 s while it is open, with Show, Hide and Quit (Quit asks first and is
missing for `can_quit:false`), the Dock badge, and "In front"/"Hidden" tags. Background helpers
(`prohibited`) are folded into one line. The nav entry shows the count of apps, polled every 10 s. App names
come from the guest, so the page builds rows with `textContent`, never `innerHTML`. The same page shows the WSM
Companion log (`/api/companion/log`, with `now_ms` for "2 min ago") and a "Send now" button
(`/api/companion/push`).

The WinUI Manager has the same page, **Running on the Mac** (first item of the Mac group, with the count
as an info badge): `src/wsm-manager-winui/Pages/RunningPage.xaml(.cs)`. One card per app, rebuilt only when
the answer changes so a poll never moves the keyboard focus. The texts and which buttons show come from
`MacApps.cs`, which has no WinUI in it and is unit-tested on Linux (`tests/manager-winui`).

### Daemon endpoints

The routes are `macapps::handle_api(method, path, body, model, now, send)`. In wsmd, `send` queues the
line in `guestint::Integration` (below); unknown `/api/mac/*` paths get 404:

| Method + path | Body | Response |
|---|---|---|
| `GET /api/mac/apps` | | `{"known","updated_ms","apps":[{bundle,name,pid,policy,hidden,active,mac_windows,windows_on_host,badge,icon,can_quit}]}` |
| `GET /api/mac/menubar` | | `{"bundle","name","pid","ax","truncated","items":[...]}` |
| `POST /api/mac/apps/activate` \| `hide` \| `quit` | `{"bundle":"com.apple.Safari"}` | `{"ok":true}`; 400 bad or protected bundle; 404 not running (hide/quit); 503 Mac not connected; 405 wrong method |
| `POST /api/mac/apps/sync` | | `{"ok":bool}` |

`stub_model(now)` provides sample data for the Manager page and for tray work without a Mac.

### wsmd wiring

`wsm/guest_integration.hpp` (`guestint::Integration`, tested in `tests/wsm_guest_integration_tests.cpp`)
holds the model and the companion hub under one mutex and queues every line for the guest. In wsmd:

- `A`/`M`/`L` guest lines go to `Integration::on_guest_event` (from the streamer's watch thread);
- one sender thread drains the queue with `send_guest_command` (ssh can take seconds; nothing else waits);
  the queue keeps at most 64 lines, drops the oldest, and keeps only the newest `W`;
- a 1 s loop calls `on_connection(streamer.watching())` (connect: `APPS_SYNC` and a fresh `W`;
  disconnect: the model and the queue are cleared), `set_host_windows(streamer.window_bundles())` and
  `tray.set_mac_apps(tray_section())`, and `MacAppsTaskbar::update(taskbar_entries())`;
- the tray's and the taskbar button's Mac app clicks call `Integration::mac_command`.

## Privacy

`A` exposes the names of running apps and `M` the menu titles of the frontmost app; window titles are
not included. Both stay on the local host-to-VM channel and are never logged. A user who does not want
this turns the agent off: `wsmg agents disable apps` stops `A`/`M` and the commands; `wsmg apps` still
works by hand.
