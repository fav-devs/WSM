# WebView2 Manager removal: parity check

The old Manager was HTML/JS in a WebView2 window (`src/wsm-manager`: `index.html`, `app.js`, `setup.html`,
`setup.js`, `styles.css`, hosted by `src/wsm-runtime/src/wsm_manager_launcher.cpp`). It was removed on branch
`feature/remove-webview`; the last commit that has it is `9a31209` (`git show 9a31209:src/wsm-manager/app.js`).
The Manager is now only the WinUI 3 app in `src/wsm-manager-winui`. This page maps every user-visible feature of
the old Manager to the WinUI page and control that provides it.

How it was checked: every element of `index.html`/`setup.html` and every handler in `app.js`/`setup.js` was listed
and looked up in the WinUI sources by name, label and endpoint. All 46 `/api/...` paths the old JS called are called
by the WinUI app too (checked by grep, list at the end). The WinUI code type-checks against the real WinUI
assemblies off Windows; nothing on this page has been run on Windows yet. To look at each page:
`pwsh scripts\smoke-winui.ps1` (live wsmd) or `-Mock ready` (no Mac) saves a PNG per page.

Since Dec 2026 the Manager has six pages made of sections (`src/wsm-manager-winui/NavMap.cs`); the classes named
below are those sections (`Sections/`): `LibrarySection` was `LibraryPage`, `GeneralSection` the General page
(`SettingsPage`), the disk-space card moved from General to `StorageSection` (Resources page), and so on.

Status: **OK** equivalent present; **PARTIAL** present with a difference; **MISSING** not present; **N/A** not needed.

## Still open (not fixed on this branch)

Nothing is MISSING. These differ from the old Manager and were left as they are:

| # | Difference | Why left / size | Where |
|---|---|---|---|
| M2 | A second start of `WsmManager.exe` brings the open Manager to the front but does not pass its switches on (`--settings`, `--page`, `--snapshots` from the tray while the Manager is open). | Medium: needs the app to receive activation (Windows App SDK `AppInstance` redirection or a window message). The old Manager had no single-instance at all, so this is new behaviour, not a regression. | launcher + `App.xaml.cs` |
| M11 | After an install, the tile says "Just installed" instead of an 8 s "Opening" spinner while the app opens. | Small, cosmetic. | `Actions.cs` (`AppActions.Watch`), `LibrarySection` |
| P3 | USB devices are listed when you press "Find devices", not when the page opens. | Deliberate: the USB scan is slow and wsmd answers one request at a time. | `DevicesSection` |
| P4 | Runtime panel: uptime, the active resource profile and the sub-label are in the panel's tooltip, not on screen. | Deliberate: the 260 px pane has two lines of room at 900 x 600. | `MainWindow.xaml` `RuntimePanel` |
| P5 | System-app folder icons aren't fetched again with `&ready=1` once macOS registered them. | Small; they refresh on the next visit. | `LibrarySection` |
| P7, P8, P10 | Some explanatory notes are tooltips (update status, network mode, host usage). | Copy rule: one short line per card. | `GeneralSection`, `NetworkSection`, `PerformanceSection` |
| P9 | Notification test result is a toast, not an inline note. | Trivial. | `NotificationsSection` |
| P13 | The full-session state note is shorter. | Trivial. | `DesktopSection` |
| P14 | Setup doesn't poll again the moment the window is re-activated (it polls on its timer). | Small. | `SetupPage` |
| P15 | The runtime password hides itself after 60 s (the old one stayed until hidden). | New, intended. | `GeneralSection` |

Fixed on this branch (were missing in the WinUI app): `--page`/`--snapshots` deep links (the tray's Snapshots
item opened Apps), palette "Start or show macOS full session", "Test network connection", "Add a port forward",
live path for "Copy Mac Files path", drag and drop install on every page (was Apps only), the slow-disk warning,
the host CPU name and "This PC has X GB and N cores" notes on Performance, and the "Free up space" note while
restore points exist. Not carried over on purpose: the setup `#done` URL (nothing opened it) and the disabled
"WSM's use of Windows CPU (Soon)" placeholder card.

## Native host (WebView2 bridge) and launcher

| Old (WebView2 host, `wsm_manager_launcher.cpp`) | WinUI equivalent | Status |
|---|---|---|
| `runtime-password:capabilities` message (page asks if the host can handle passwords) | `Bridge.Available` (`Bridge.cs`: `wsm_manager_bridge.dll` loads and `wsm_bridge_version` answers); password rows hidden without it | OK |
| `runtime-password:get` (with a pending change: wake macOS via `POST /api/vm/start`, reconcile over SSH, then read) | `Bridge.GetRuntimePassword` (`wsm_bridge_runtime_password_pending` / `_reconcile` / `_read`, off the UI thread) (`Bridge.Wake`: `POST /api/vm/start` first); `GeneralSection` runtime password card | OK |
| `runtime-password:set:<pw>` (printable ASCII only, one change at a time, wakes macOS first) | `Bridge.ChangeRuntimePassword` (`wsm_bridge_runtime_password_change`); `GeneralSection` | OK |
| `full-session-password:get` (DPAPI file, handed over only on Reveal) | `Bridge.GetFullSessionPassword` (`wsm_bridge_session_password_read`); `DesktopSection` `SessionPwShow`, hidden again after 30 s | OK |
| Message origin check (only `http://127.0.0.1:17421/`) | N/A: in-process P/Invoke, no page can send messages | OK |
| Drag and drop: `chrome.webview.postMessageWithAdditionalObjects("install", files)`, host replies `{installPath}`, page calls `POST /api/apps/install` | Native drop: `LibrarySection` `Page_Drop` and `MainWindow` `PageFrame_Drop` read `IStorageItem.Path` -> `AppActions.InstallFile` -> `POST /api/apps/install` | OK |
| Hotkey capture (page `keydown`, sent to `POST /api/settings/desktop-hotkey` and `/api/settings/hotkeys`) | `DesktopSection` `HotkeyChange_PreviewKeyDown` (letters, digits, F1-F24 + modifiers: what wsmd's `parse_hotkey` accepts); `Integration.cs` shortcut capture dialog for General > Keyboard shortcuts (wsmd chord names) | OK |
| App picker: `POST /api/dialog/pick-app` (wsmd shows the Open dialog owned by the Manager window) | `AppActions.PickAndInstall` (`Actions.cs`) calls the same endpoint; wsmd finds the WinUI window as owner (`wsm/manager_window.hpp`) | OK |
| Storage folder picker: `POST /api/setup/storage` (wsmd folder dialog) | `SetupPage` "Choose storage location"; same owner lookup | OK |
| Start wsmd if it isn't running | `WsmManager.exe` (`ensure_wsmd_running`) | OK |
| wsmd watchdog (restart a crashed wsmd, at most 3 a minute) | `WsmManager.exe` while the app is open | OK |
| Light/dark title bar following Windows (`WM_SETTINGCHANGE` -> `apply_frame`), Mica | WinUI: `MicaBackdrop`, theme follows Windows by itself | OK |
| `--settings`, `--setup` | passed to the app (`StartOptions`) | OK |
| `--snapshots` (tray Snapshots) -> `#snapshots` | `--page Snapshots` | OK |
| Opens `/setup` when `runtime-ready.json` is missing | `MainWindow.StartAsync` (also asks `GET /api/setup/progress`, so a finished setup under another root isn't repeated) | OK |
| Tray Quit closes the Manager (`WM_CLOSE` to `WsmManager.exe`) | launcher's hidden window forwards `WM_CLOSE` to the app; job object ends it if needed; wsmd also closes a `WsmManagerWinUI.exe` started directly | OK |
| One window per start (no single instance) | one Manager per WSM root; a second start activates it (switches not passed on, M2) | OK |
| WebView2 missing or failing: blank window | app missing or crashing at start: native error "reinstall/repair WSM"; no fallback UI | OK |
| `manager-ui` file, `WSM_MANAGER_UI`, `--winui`, `--webview` | ignored | N/A |

## Detailed inventory

Status: OK = equivalent present; PARTIAL = present with a difference; MISSING = not present; N/A = not applicable to WinUI.

### Shell: sidebar, navigation, runtime panel

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Brand / app title (index.html:12-18) | - | MainWindow.xaml title bar, `Title = "WSM"` (MainWindow.xaml.cs:53) | OK | |
| Search button "Search  Ctrl K" #open-palette (index.html:19) | - | MainWindow.xaml PaletteButton + title-bar AutoSuggestBox (Ctrl+E) | OK | WinUI adds a search box with SearchIndex |
| Nav "Apps" #nav-apps with app count badge #count (index.html:24) | GET /api/apps | MainWindow.xaml NavigationView item Library + InfoBadge | OK | |
| Nav "Desktop" (index.html:25) | - | Nav item Desktop (Mac group) | OK | |
| Nav "Files" (index.html:26) | - | Nav item Files | OK | |
| Nav "Developer" (index.html:27) | - | Nav item Developer | OK | |
| Nav "Snapshots" (index.html:28) | - | Nav item Snapshots | OK | |
| Nav "Network" (index.html:29) | - | Nav item Network | OK | |
| Nav "Performance" (index.html:30) | - | Nav item Performance | OK | |
| Nav "Settings" #open-settings (index.html:33) | - | Settings page (`SettingsPage`), General section (`GeneralSection`) | OK | Settings split into General, Notifications, Links, Devices, Configuration (since Dec 2026: Settings = General + Mac settings + Configuration; Notifications and Links on other pages) |
| Runtime title #rt-title (index.html:37) | GET /api/vm/status | MainWindow.xaml RuntimePanel | OK | |
| Runtime dot + label #rt-dot/#rt-label (index.html:38) | GET /api/vm/status, /api/provision/status | RtDot, RtLabel | OK | |
| Runtime sub-label #rt-sub (index.html:38) | - | RuntimePanel tooltip | PARTIAL | tooltip only |
| Memory meter #rt-meter + #rt-mem (index.html:39-40) | /api/vm/status | RtMeter, RtMem | OK | |
| Uptime #rt-uptime (index.html:41) | /api/vm/status | tooltip | PARTIAL | tooltip only |
| Active profile row #rt-profile (index.html:42) | GET /api/vm/profile | tooltip | PARTIAL | tooltip only |
| Sleep / Wake #rt-toggle (index.html:44, app.js 549) | POST /api/vm/sleep, POST /api/vm/start | RtToggle -> Wsm.ToggleSleepAsync (Wsm.cs) | OK | |
| Shut down #rt-stop with confirm (index.html:45, app.js 553-559) | POST /api/vm/stop | RtStop -> Wsm.ShutDownAsync (confirm) | OK | |
| Status polling 2.5 s (app.js ~1895) | GET /api/vm/status, /api/provision/status, /api/windows | Wsm.RefreshRuntimeAsync timer | OK | |
| Apps polling 10 s (app.js ~1890) | GET /api/apps | Wsm apps refresh | OK | |
| Host polling 5 s (app.js ~1900) | GET /api/system | Wsm system refresh | OK | |
| Window min size 960x640 (launcher, old) | - | MainWindow min 900x600, start 1100x720 | OK | slightly smaller min |
| Light/dark theme follows Windows (launcher ImmersiveColorSet) | - | WinUI follows system theme | OK | |

### Global: palette, keyboard, toasts, dialogs, deep links, drag-drop, host bridge

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Command palette dialog #palette/#pal-input/#pal-list (index.html:531-536) | - | Actions.cs Palette + MainWindow palette UI | OK | |
| Ctrl+K toggles palette (app.js 1734) | - | MainWindow KeyboardAccelerator Ctrl+K | OK | |
| Palette: Go to <8 pages> (app.js 1687) | - | Palette "Go to" all 12 pages | OK | |
| Palette: Open/Close Mac desktop | POST /api/desktop | Palette desktop toggle | OK | |
| Palette: Start macOS full session | POST /api/session/start | Actions.cs Palette "Start or show macOS full session" -> DesktopSection.StartOrShowSessionAsync | OK | fixed on this branch |
| Palette: Show macOS full session | POST /api/session/show | same palette item (shows when running) | OK | fixed on this branch |
| Palette: Install an app | POST /api/dialog/pick-app | Palette Install app -> AppActions.PickAndInstall | OK | |
| Palette: Sleep / Wake | POST /api/vm/sleep, /api/vm/start | Palette Sleep/Wake | OK | |
| Palette: Shut down | POST /api/vm/stop | Palette Shut down | OK | |
| Palette: Check for updates | POST /api/update/check | Palette Check for updates -> Updates.Run | OK | |
| Palette: Test network connection | POST /api/net/test | Actions.cs Palette -> NetworkSection.RunTest (TestButton) | OK | fixed on this branch |
| Palette: Add a port forward | - | Actions.cs Palette -> NetworkSection.FocusNewForward (FwdHost) | OK | fixed on this branch |
| Palette: Copy SSH command | - | Palette Copy SSH | OK | |
| Palette: Copy bug report | - | Palette Copy bug report -> Diagnostics.CopyBugReport | OK | adds "Manager: WinUI" |
| Palette: Save logs | POST /api/diagnostics/export | Palette Save logs | OK | |
| Palette: Open Mac files folder | POST /api/files/open | Palette Open Mac files folder | OK | |
| Palette: Open Windows Terminal | POST /api/terminal/open | Palette Open Windows Terminal | OK | |
| Palette: Check developer tools | POST /api/dev/refresh | Palette Check developer tools | OK | |
| Palette: Start/Stop Mac file provider | POST /api/files/start, /api/files/stop | Palette Start/Stop file provider | OK | |
| Palette: Copy Mac Files path | GET /api/files/status | Palette Copy Mac Files path (live path, default as fallback) | OK | fixed on this branch |
| Palette: Open <app> | POST /api/apps/launch | Palette Open <app> | OK | |
| Palette: (new) Free up space | POST /api/vm/compact | Palette Free up space | OK | WinUI extra |
| Escape closes menus/dialogs (app.js ~530) | - | WinUI flyouts/ContentDialog default | OK | |
| Toast #toast, 7 s error / 4.2 s else (app.js 1740) | - | MainWindow ToastBar (InfoBar), Ui.Toast | OK | |
| Confirm dialog #confirm (index.html:546-552, app.js 490) | - | Ui.Confirm (ContentDialog, destructive variant) | OK | |
| Hash deep links #library ... #settings (app.js 503-536, 1937) | - | `--page <tag or title>` (App.xaml.cs StartOptions -> MainWindow ctor) | OK | fixed on this branch |
| `--settings` switch | - | App.xaml.cs `argv.Contains("--settings")` | OK | |
| `--setup` switch (/setup) | - | App.xaml.cs `--setup` -> SetupPage | OK | |
| `--snapshots` switch (tray Snapshots, wsmd.cpp) | - | launcher -> `--page Snapshots`; app also accepts `--snapshots` | OK | fixed on this branch |
| `--screenshot <file>` (new, for smoke/parity checks) | - | App.xaml.cs + Shot.cs | OK | new |
| Auto choose /setup vs / via runtime-ready.json (launcher, old) | GET /api/setup/progress | MainWindow.StartAsync checks /api/setup/progress | OK | |
| Drag-drop anywhere: dragenter/over/leave/drop overlay (index.html:527-529, app.js 441-453) | postMessageWithAdditionalObjects("install") -> {installPath} -> POST /api/apps/install | LibrarySection.xaml AllowDrop, Page_DragOver/DragLeave/Page_Drop -> AppActions.InstallFile, DropOverlay | OK | anywhere since this branch: LibrarySection handles its own drops, MainWindow PageFrame_Drop the other pages (switches to Apps to show progress) |
| Drop fallback toast when host not available (app.js ~450) | - | N/A (native drop) | OK | |
| Bridge `runtime-password:capabilities` (app.js 440, launcher) | host message | Bridge.Available (wsm_manager_bridge.dll) | OK | |
| Bridge `runtime-password:get` (pending -> wake -> reconcile) | host message, POST /api/vm/start | Bridge.GetRuntimePassword + Wake | OK | |
| Bridge `runtime-password:set:<pw>` | host message | Bridge.ChangeRuntimePassword | OK | |
| Bridge `full-session-password:get` | host message | Bridge.GetFullSessionPassword | OK | |
| Source-origin trust check on messages (launcher) | - | N/A (in-process P/Invoke) | OK | |
| Single instance | - | launcher mutex + activate existing window | OK | switches of a 2nd launch are not passed on (M2) |
| Start wsmd if not running (launcher) | TCP 127.0.0.1:17421 | launcher ensure_wsmd_running | OK | still in launcher |
| wsmd watchdog 3/min (launcher) | - | launcher wsmd_watchdog_tick | OK | |
| Close on tray Quit (WM_CLOSE) | - | launcher HostProc forwards WM_CLOSE + job object | OK | |
| wsmd picker owner window (FindWindow WsmNativeManagerWindow) | - | manager_window.hpp find_manager_window() | OK | |
| Error when Manager can't start | - | launcher show_error (missing exe / crash < 4 s) | OK | WebView fallback removed |

### Apps (view-library)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Title "Apps" (index.html:55) | - | LibrarySection header | OK | |
| Status line #status-text (index.html:56, app.js 65-77) | /api/vm/status | LibrarySection StatusBadge | OK | |
| Status action "Restart" (crashed) | POST /api/vm/start | StatusAction Restart | OK | |
| Status action "Set up now" | -> /setup | StatusAction Set up now -> ShowSetup | OK | |
| "Open Mac desktop" #open-desktop (index.html:59) | POST /api/desktop | DesktopButton | OK | |
| "Add app" #add-app (index.html:60) | POST /api/dialog/pick-app | Install button -> AppActions.PickAndInstall (Actions.cs:101) | OK | |
| Desktop hint #desktop-hint (index.html:63) | - | LibrarySection hint text | OK | |
| Service unreachable banner + "Try again" (app.js 129-137) | - | Unreachable InfoBar + Try again | OK | |
| Desktop/profile banner #desktop-bar (index.html:66) | /api/desktop, /api/vm/profile | MainWindow Banner ("Back to app windows", restarting) | OK | |
| Empty state + "Choose a file" #empty-add (index.html:67-71) | POST /api/dialog/pick-app | Empty panel + Choose a file | OK | |
| Shelf of tiles #shelf (index.html:72) | GET /api/apps | Shelf GridView | OK | |
| Tile icon (app.js 145) | GET /api/apps/icon?id&size(&t) | Api.IconUrl (Api.cs:54) | OK | |
| Tile click opens app (app.js 164) | POST /api/apps/launch | tile click -> AppActions.Open | OK | |
| Launch hint toast, 20 s check, 45 s timeout (app.js 300-329) | POST /api/apps/check | AppActions.Open/Watch | OK | |
| Tile note Opening/Open/"Apple silicon only"/version (app.js 178) | - | tile note binding | OK | |
| Install progress tile (app.js installTile) | GET /api/apps/install/status | installing tile | OK | |
| Install poll 0.5 s / 2 s (app.js 385-411) | GET /api/apps/install/status | AppActions.Watch | OK | |
| Toast "X was added to your apps." / "X is installed and opening." | - | AppActions.Watch toasts | OK | |
| Busy "Opening" 8 s after install (app.js ~408) | - | "Just installed" note | PARTIAL | M11: the tile says "Just installed", not a spinner while the app opens |
| Install from dropped file (app.js 372) | POST /api/apps/install | AppActions.InstallFile | OK | |
| Built-in Safari / App Store tiles (app.js 361-370) | POST /api/apps/add-builtin | Actions.cs Builtin + AppActions.AddBuiltin | OK | |
| System apps folder tile with 4 minis (app.js SYSTEM_APPS) | /api/apps/icon | system folder tile | OK | |
| Mini icons refresh with &ready=1 (app.js ~295) | /api/apps/icon?ready=1 | - | PARTIAL | P5 |
| System apps dialog #system-apps (index.html:538-544), 38 apps | POST /api/apps/launch | ShowSystemApps ContentDialog, SystemApps list (38) | OK | |
| Context menu Open/Uninstall #menu (index.html:564-567) | - | Shelf_ContextRequested MenuFlyout | OK | WinUI adds library items |
| Context menu keyboard nav (app.js 456-470) | - | MenuFlyout built-in | OK | |
| Uninstall confirm (app.js 475-487) | POST /api/apps/remove | AppActions.Remove (destructive confirm) | OK | |
| Tile template #tile-tpl (index.html:556) | - | DataTemplate | OK | |
| (new) App library updates / App settings | /api/library/*, /api/settings/integration | LibrarySection.Updates.cs, UpdatesButton | OK | WinUI extra |

### Desktop (view-desktop)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Title + "Open/Close Mac desktop" #desk-toggle (index.html:79-80) | POST /api/desktop | DesktopSection ToggleButton | OK | |
| "Open full session" #open-session (index.html:80) | POST /api/session/start | SessionHeaderButton | OK | |
| Unavailable notice #desktop-unavailable (index.html:83) | /api/desktop | Unavailable InfoBar | OK | |
| Status hero #desk-state/#desk-detail (index.html:85) | GET /api/desktop | StateBadge, WhereBadge, Preview | OK | |
| Guest/client/keys facts (index.html:86) | GET /api/desktop | GuestText, ClientText, KeysText | OK | |
| Pending change note #desk-pending (index.html:88) | - | PendingNote | OK | |
| Monitor select #desk-monitor (index.html:132) | POST /api/desktop | MonitorBox | OK | |
| Scale seg Fit/Fill/Integer/Native + note (index.html:133-134) | POST /api/desktop | ScaleBox + notes | OK | ComboBox instead of segmented |
| Arrow-key segmented navigation (app.js ~1300) | - | ComboBox keyboard | OK | |
| Window style Borderless/Window #desk-style (index.html:138) | POST /api/desktop | StyleBox | OK | |
| Filter Auto/Bicubic/Lanczos/Bilinear/Nearest #desk-filter (index.html:139) | POST /api/desktop | FilterBox | OK | |
| Show Mac cursor #desk-cursor (index.html:140) | POST /api/desktop | CursorSwitch | OK | |
| Match resolution (Experimental) #desk-match (index.html:141) | POST /api/desktop | MatchSwitch | OK | |
| restart_required confirm + restarting tracking (app.js 1207-1326) | POST /api/desktop | Desk.SendAsync confirm + Profiles.TrackRestart | OK | |
| Config persisted (localStorage wsm-desktop-config) | - | Store "desktop" (Desk.cs) | OK | |
| Cmd key mapping #desk-cmd (index.html:145) | POST /api/desktop | CmdSwitch | OK | |
| Capture system keys #desk-capture (index.html:146) | POST /api/desktop | CaptureSwitch | OK | |
| Toggle hotkey text + "Change" capture #hk-toggle (index.html:147, app.js 1327-1356) | POST /api/settings/desktop-hotkey | DesktopSection HotkeyText, HotkeyChange (PreviewKeyDown capture) | OK | letters, digits, F1-F24: exactly what wsmd's parse_hotkey accepts (desktop_input.hpp); the old capture sent other keys that wsmd rejected |
| Turn off hotkey #hk-off | POST /api/settings/desktop-hotkey "" | HotkeyOff | OK | |
| Hotkey status/msg #hk-status/#hk-msg (index.html:147-149) | - | HotkeyMsg | OK | |
| Fixed Ctrl+Alt+Win release text | - | DesktopSection fixed text | OK | |

### Full macOS session (session-group, index.html:89-129)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Session state title + note (index.html:92) | GET /api/session | SessionCard header/description | PARTIAL | P13 shorter note |
| Start #session-start (index.html:93) | POST /api/session/start (restart_for_profile) | SessionStart | OK | |
| Stop #session-stop (index.html:93) | POST /api/session/stop | SessionStop | OK | |
| Show | POST /api/session/show | SessionHeaderButton / Show | OK | |
| Error row #session-error (index.html:95) | /api/session | SessionErrorCard | OK | |
| Sign-in select #session-signin (index.html:98) | POST /api/session/settings | SessionSignIn | OK | |
| Account name #session-account + validation msg (index.html:102-104, reserved names) | POST /api/session/settings | SessionAccount + SessionAccountMsg | OK | |
| Administrator #session-admin (index.html:107) | POST /api/session/settings | SessionAdmin | OK | |
| Password output + Reveal + Copy (index.html:110-111) | full-session-password:get | SessionPwCard SessionPw/SessionPwShow/SessionPwCopy | OK | |
| 30 s auto-hide of revealed password | - | 30 s hide | OK | |
| Region #session-region (index.html:115) | POST /api/session/settings | SessionRegion | OK | |
| Time zone #session-tz (index.html:119) | POST /api/session/settings | SessionTz | OK | |
| Force full session #session-force (index.html:123) | POST /api/session/settings | SessionForce | OK | |
| Start menu shortcut #session-lnk (index.html:127) | POST /api/session/shortcut | SessionLnk | OK | |

### Files (view-files)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Mac Files path #files-path (index.html:160) | GET /api/files/status | FilesSection PathText | OK | |
| Copy path #files-copy (index.html:161) | - | copy path button | OK | |
| Open #files-open (index.html:161) | POST /api/files/open | OpenButton | OK | |
| File provider "Soon" tag #files-soon (index.html:162) | - | SoonTag | OK | |
| Provider state #files-state (index.html:162) | GET /api/files/status | ProviderBadge | OK | |
| Start / Stop provider #files-start/#files-stop (index.html:163) | POST /api/files/start, /api/files/stop | ProviderCard Start/Stop | OK | |
| Share Windows folders #share-toggle (index.html:167) | GET/POST /api/share | ShareSwitch + ShareBadge | OK | |
| "Show in Finder" #open-shared (index.html:168) | POST /api/fs/open | Show in Finder | OK | |
| Clipboard state #clip-state/#clip-note (index.html:444) | GET /api/clipboard | ClipCard ToMacBadge/FromMacBadge/ClipBadge | OK | moved from Settings |
| Drag-and-drop status #dnd-state (index.html:443) | - | FilesSection card "Drop a Mac app on WSM to install it" + "Available" tag | OK | |

### Developer (view-developer)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| SSH command #ssh-cmd (index.html:179) | - | "ssh wsm" tag | OK | |
| Copy #ssh-copy (index.html:180) | - | copy button | OK | |
| Open Windows Terminal #ssh-open (index.html:180) | POST /api/terminal/open | Open Windows Terminal (MacTools.OpenTerminal) | OK | |
| Dev note #dev-note (index.html:184) | GET /api/dev/status | DevBadge | OK | |
| Check again #dev-refresh (index.html:184) | POST /api/dev/refresh | CheckButton | OK | |
| Xcode #dev-xcode (index.html:185) | GET /api/dev/status | XcodeBadge | OK | |
| Command Line Tools #dev-clt (index.html:186) | GET /api/dev/status | CltBadge | OK | |
| Simulators #dev-sims (index.html:187) | GET /api/dev/status | SimsCard | OK | |
| Signing identities #dev-ids (index.html:188) | GET /api/dev/status | IdsCard | OK | |

### Snapshots (view-snapshots)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Create restore point #snap-create (index.html:196) | POST /api/snapshots {action:create} | CreateHeader/CreateButton | OK | |
| Unavailable notice #snap-unavailable (index.html:198) | GET /api/snapshots | Unavailable InfoBar | OK | |
| Job row title/text/bar (index.html:201-203) | GET /api/snapshots | JobBar/JobProgress | OK | |
| Blocked row (index.html:204) | GET /api/snapshots | BlockedBar | OK | |
| Disk space note/meter/detail (index.html:209-211) | GET /api/snapshots/space | DiskText/FreeBadge/SpaceBar/SpaceDetail | OK | |
| New point name #snap-name (index.html:219) | POST /api/snapshots create | SnapName | OK | |
| New point notes #snap-notes (index.html:220) | POST /api/snapshots create | SnapNotes | OK | |
| Point list #snap-list (index.html:225) | GET /api/snapshots | PointList timeline | OK | notes as tooltip |
| Restore point (with shutdown_first ask) | POST /api/snapshots {action:restore} | Restore button + confirm | OK | |
| Delete point | POST /api/snapshots {action:delete} | More flyout Delete | OK | |
| Export point | POST /api/snapshots {action:export} | More flyout Export | OK | |
| Clone from point | POST /api/vm/clone {label,from_seq,compress} | More flyout Clone | OK | |
| Keep automatic points 1/2/3/5/10/All #snap-keep (index.html:231) | POST /api/snapshots {action:settings,max_auto} | KeepBox | OK | |
| Before updates #snap-upd (index.html:235) | settings auto_update | UpdSwitch | OK | |
| Before repair #snap-rep (index.html:239) | settings auto_repair | RepSwitch | OK | |
| Reserve 4/8/16/32 GB #snap-reserve (index.html:243) | settings reserve_gb | ReserveBox | OK | |
| Backup folder #snap-bk-dir (index.html:253, localStorage wsm-backup-dir) | - | BackupDir + Browse (FolderPicker, Store "backup-dir") | OK | WinUI adds picker |
| Import folder #snap-imp-dir + Import #snap-imp (index.html:260-261) | POST /api/snapshots {action:import} | ImportDir + Browse + ImportButton | OK | |
| Clone name + Clone #snap-clone (index.html:272-273) | POST /api/vm/clone | CloneCard/CloneName/CloneButton | OK | |
| VM list + Make active #snap-vms (index.html:276) | GET /api/vms, POST /api/vm/activate {dir} | VmList Make active | OK | |
| "Done." toast after actions | - | Ui.Toast | OK | |

### Performance (view-performance)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| macOS memory card + sparkline (index.html:287) | /api/vm/status | MemText/MemSub/Spark | OK | |
| Windows memory card + meter (index.html:288) | GET /api/system | HostText/HostSub/HostBar | OK | |
| Host CPU name in subtitle (app.js ~1555) | /api/system cpu_name | PerformanceSection HostSub | OK | fixed on this branch |
| Uptime + state (index.html:289) | /api/vm/status | UptimeText, StateBadge | OK | |
| CPUs + GPU (index.html:290) | /api/vm/status, /api/settings/gpu | CpusText/CpusSub/CoreGrid, GpuText | OK | |
| Open windows + mode (index.html:291) | /api/windows | OpenText, AppsBadge "Mac desktop" | OK | |
| "WSM's use of Windows CPU" Soon card (index.html:292) | - | - | N/A | a disabled placeholder for an unbuilt feature; left out on purpose |
| Memory select #res-memory (index.html:299) | GET/POST /api/settings/resources "cpus mib" | ResourcesCard MemBox | OK | |
| CPUs select #res-cpus (index.html:299) | same | CpuBox | OK | |
| Apply + restart prompt #res-apply (index.html:300) | POST /api/settings/resources, /api/vm/stop+start | ApplyButton | OK | |
| "This PC has X GB and N cores." #resources-note (index.html:298) | /api/settings/resources | PerformanceSection ResourcesCard description | OK | fixed on this branch |
| Host usage Balanced/Low/Unlimited #hostuse (index.html:303) | GET/POST /api/settings/host-usage | HostUseBox + HostUseBadge | OK | |
| Host usage notes #hostuse-note (index.html:302) | - | item tooltips / note | PARTIAL | P10 |
| Idle shutdown #idle-shutdown-toggle (index.html:305) | GET/POST /api/settings/idle-shutdown | IdleSwitch | OK | |
| Idle recommendation note #idle-shutdown-note (index.html:304) | - | IdleCard description | OK | |
| Idle timeout (disabled, Soon) #idle-timeout (index.html:306) | - | disabled "Coming soon" card | OK | |
| Resource profiles toggle #profiles-toggle (index.html:316) | POST /api/settings/resource-profiles {enabled} | ProfilesSwitch | OK | |
| Lean CPUs/memory steppers (index.html:318-326) | POST /api/settings/resource-profiles {lean,desktop} | LeanCpus/LeanMem NumberBox | OK | |
| Desktop CPUs/memory steppers (index.html:327-335) | same | DeskCpus/DeskMem NumberBox | OK | |
| Desktop >= lean rule, 700 ms debounce (app.js 700-738) | - | NumberBox handlers | OK | |
| Profile limits text #profile-limits (index.html:336) | /api/vm/profile host | PerformanceSection LimitsText (with this PC's memory and cores) | OK | fixed on this branch |
| Active profile / restart tracking (app.js trackProfileRestart) | GET /api/vm/profile | Desk.cs Profiles.TrackRestart + Banner | OK | |

### Network (view-network)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Status / diagram (index.html:346-350) | GET /api/net/status | NetBadge/ModeBadge/AdapterBadge/Diagram | OK | |
| Mode chips NAT / Bridged (index.html:351-354) | POST /api/net/mode | ModeBox NAT/LAN | OK | |
| Mode note #net-mode-note (index.html:350) | - | item tooltips | PARTIAL | P8 |
| Bridge adapter select #net-adapter (index.html:358) | POST /api/net/mode | AdapterCard/AdapterBox | OK | |
| Auto-pick adapter (app.js ~1470) | /api/net/status | AdapterBox default | OK | |
| Bridge notice (index.html:359-361) | - | BridgeNotice | OK | |
| Restart to apply #net-restart (index.html:366) | POST /api/vm/stop + /api/vm/start | RestartCard | OK | |
| Connection facts #net-facts (index.html:372-373) | GET /api/net/status | ConnCard facts | OK | |
| Forward list #net-fwd-list (index.html:380) | GET /api/net/status | FwdCard list | OK | |
| Empty forwards text with SSH port | - | "No forwards yet" | PARTIAL | P8 |
| Forward host/guest/proto/bind/label inputs (index.html:382-386) | - | FwdHost/FwdGuest/FwdProto/FwdBind/FwdLabel | OK | |
| Add forward #fwd-add + #fwd-msg (index.html:387-389) | POST /api/net/forward | FwdAdd + FwdMsg | OK | |
| Remove forward | POST /api/net/forward/remove | Remove buttons | OK | |
| Test connection #net-test + #net-checks (index.html:396) | POST /api/net/test | TestCard TestButton + results | OK | |
| Help details 5 items #net-help (index.html:397-405) | - | HelpCard 5 items | OK | |

### Settings: General

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Runtime version/state/memory (index.html:416) | /api/vm/status | GeneralSection RuntimeCard RuntimeBadge/RuntimeMem | OK | |
| Start at sign-in #auto-start-toggle (index.html:417) | GET/POST /api/settings/auto-start | AutoStartSwitch | OK | |
| Text size Auto/100..250 #ui-scale-select (index.html:418) | GET/POST /api/settings/ui-scale | ScaleBox | OK | |
| UI scale note (index.html:418) | - | ScaleBox description | OK | |
| Storage note + drive kind (index.html:419) | GET /api/system/storage | StorageCard DriveBadge | OK | |
| Free up space #free-space (index.html:419) | POST /api/vm/compact | Free up space button | OK | |
| Free-space tooltip when restore points exist | /api/snapshots | StorageSection FreeSpaceButton tooltip | OK | fixed on this branch |
| Slow-disk toast once per session (app.js 1908-1920) | /api/system/storage | MainWindow.CheckStorageAsync (once per run) | OK | fixed on this branch |

### Settings: Windows integration (shell-section)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Taskbar previews #iconic-toggle (index.html:425) | GET/POST /api/settings/iconic-thumbnails | TaskbarSection IconicSwitch | OK | no success toast (P12) |
| Microphone #mic-toggle (index.html:426) | GET/POST /api/settings/audio-input | DevicesSection MicCard MicSwitch + MicBadge | OK | |
| Mic windows_consent denied note | /api/settings/audio-input | MicBadge/description | OK | |
| Native resampling #native-toggle (index.html:427) | GET/POST /api/settings/native-resample | NativeCard/NativeSwitch | OK | no success toast (P12) |

### Settings: Hotkeys

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Hotkey list #hotkeys-group (index.html:431-434) | GET /api/settings/hotkeys | ShortcutsSection/ShortcutList | OK | |
| Change chord (capture) | POST /api/settings/hotkeys {action,chord} | edit dialog (Integration.cs ShortcutDialog) | OK | |
| Turn off | POST chord "" | Turn off | OK | |
| Reset | POST reset | Reset | OK | |
| Conflict message | - | dialog message | OK | |

### Settings: Graphics, Clipboard, Notifications, Links, Second display, Camera

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| GPU select #gpu-select (index.html:438) | GET/POST /api/settings/gpu | GpuCard/GpuBox | OK | |
| Experimental GPU confirm + restart prompt (app.js 564-593) | POST /api/vm/stop + /api/vm/start | GpuBox handler | OK | |
| GPU note #gpu-note | - | GpuCard description | OK | |
| Clipboard #clip-state (index.html:444) | GET /api/clipboard | FilesSection ClipCard | OK | moved |
| Notifications on #notify-toggle (index.html:449) | GET/POST /api/settings/notifications | NotificationsSection NotifySwitch | OK | |
| Respect Focus assist #notify-dnd-toggle (index.html:450) | same, respect_focus_assist | NotifyDndSwitch | OK | |
| Show message body #notify-body-toggle (index.html:451) | same, show_body | NotifyBodySwitch | OK | |
| Per-app mode list #notify-apps-list (index.html:452-455) | same, apps[{bundle,mode}] | NotifyAppsCard ComboBoxes | OK | |
| Send test #notify-test + note (index.html:456) | POST /api/notify/test | NotifyTest (toast) | PARTIAL | P9 |
| Mac links open in Windows #links-m2w-toggle (index.html:461) | GET/POST /api/settings/links | LinksSection LinksSwitch | OK | |
| Default target #links-default (index.html:462) | same | LinksDefault | OK | |
| Rules list #links-rules-list (index.html:465) | same, rules[{match,target}] | LinkRulesCard | OK | |
| Rule host/target/Add + msg (index.html:466-471) | same, host validation | LinkHost/LinkTarget/Add rule/LinkMsg | OK | |
| Remove rule | same | Remove | OK | |
| Second display #second-toggle (index.html:477) | removed (superseded by the canvas display) | - | removed | |
| Camera / microphone "Soon" (index.html:482) | - | Webcam "Coming soon" | OK | |

### Settings: Updates, macOS account, Devices, Diagnostics, About

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Current version #update-current (index.html:487) | GET /api/update/status | UpdateCard | OK | |
| Update note #update-note | GET /api/update/status | tooltip | PARTIAL | P7 |
| Check / Install #update-action (+ install confirm, 1.5 s poll) | POST /api/update/check, /api/update/install | UpdateButton (Updates.Run) | OK | |
| Auto updates #update-auto (index.html:488) | POST /api/update/auto on/off | AutoUpdateSwitch | OK | |
| macOS account section (shown when bridge capable) (index.html:491) | runtime-password:capabilities | AccountSection (Bridge.Available) | OK | |
| Runtime password + Show (index.html:496) | runtime-password:get | PasswordCard PasswordText/PasswordShow | OK | 60 s auto-hide (P15) |
| Copy runtime password | - | PasswordCopy | OK | WinUI extra |
| Change password form new/confirm/save (index.html:497-501) | runtime-password:set | NewPassword/ConfirmPassword/SavePassword | OK | |
| 8-128 printable validation + message #password-message (app.js 1176-1198) | - | PasswordMessage | OK | |
| USB refresh #usb-refresh (index.html:510) | GET /api/usb/devices | DevicesSection UsbRefresh "Find devices" | OK | |
| USB list auto-loaded on open #usb-devices (index.html:511) | GET /api/usb/devices | on demand only | PARTIAL | P3 |
| USB attach / detach (app.js 1138-1167) | POST /api/usb/attach, /api/usb/detach "bus address product vendor" | UsbCard per-device buttons | OK | |
| Save logs #export-report (index.html:516) | POST /api/diagnostics/export | Save logs | OK | |
| Copy details #copy-report (index.html:517) | - | Copy details | OK | |
| Repair link -> /setup (index.html:518) | - | Repair -> ShowSetup (with confirm) | OK | |
| About text #about (index.html:521) | /api/update/status | GeneralSection about | OK | |
| (new) Configuration page | /api/config/* | ConfigurationSection | OK | WinUI extra |

### Setup wizard (setup.html / setup.js)

| Old feature (control/label, file:line) | API / message | WinUI equivalent (file, control) | Status | Note |
|---|---|---|---|---|
| Rail: Welcome/Resources/Review/Install (setup.html) | - | SetupPage rail | OK | |
| Rail foot text | - | rail note | OK | |
| Plan load (setup.js) | GET /api/setup/plan | SetupPage | OK | |
| Welcome points: reuse installer, download size, minutes, disk needed | /api/setup/plan | Welcome panel | OK | |
| Offline notice | /api/setup/plan | offline notice + Try again | OK | WinUI adds Try again |
| Continue | - | Continue | OK | |
| "Back to WSM" when runtime ready | - | Back to WSM (RuntimeReady) | OK | WinUI extra |
| Memory chips MEM_CHOICES | GET /api/settings/resources | RadioButtons | OK | |
| CPU chips CPU_CHOICES | GET /api/settings/resources | RadioButtons | OK | |
| Chip arrow-key navigation | - | RadioButtons keyboard | OK | |
| Host note | /api/setup/plan | host note | OK | |
| Mode "Full compatibility - Selected" | - | Full compatibility | OK | |
| Review facts: Runtime, Download, Space needed, Free space, Drive kind, Storage folder, Resources, Time | /api/setup/plan | Review facts | OK | |
| Choose storage location | POST /api/setup/storage | Choose storage location (Api.Dialog) | OK | |
| Alerts: HDD / USB drive + fast drive suggestion | /api/setup/plan | alerts | OK | |
| Alert: ARM emulated | /api/setup/plan | alert | OK | |
| Alert: WHPX unavailable + Check again | /api/setup/plan | alert + Check again | OK | |
| Alert: low space | /api/setup/plan | alert | OK | |
| License link apple.com/legal/sla | - | Hyperlink | OK | |
| Install disabled when low space or no WHPX | - | Install macOS disabled | OK | |
| Back button | - | Back | OK | |
| Start: save resources if changed, then begin {runtime, license_accepted} | POST /api/settings/resources, POST /api/setup/begin | StartInstall | OK | |
| Install progress bar + 5 phases | GET /api/setup/progress | phases + ProgressRing | OK | |
| Indeterminate states | - | ProgressRing | OK | |
| "Step x of 5" | - | step text | OK | |
| Elapsed timer (localStorage wsm-setup-start) | - | Store "setup-start" | OK | |
| "Already on this PC" phase state | - | phase state | OK | |
| Poll every 2 s | GET /api/setup/progress | Poll 2 s | OK | |
| Lost contact after 3 failures | - | lost-contact notice | OK | |
| Idle notice after 4 + "Review and start again" | - | idle notice + button | OK | |
| Catch-up poll on visibilitychange | - | - | PARTIAL | P14 |
| Failure: log path | /api/setup/progress | ShowFailure log path | OK | |
| Failure: Save diagnostic report | POST /api/diagnostics/export | Save diagnostic report | OK | |
| Failure: Try again {retry:true} | POST /api/setup/begin | Try again | OK | |
| Resume to Install view on load if running/failed | /api/setup/progress | resume on navigation | OK | |
| #done deep link | - | - | N/A | only reachable by typing the URL; nothing opened /setup#done. The wizard reaches Done by itself |
| Done view + "Open WSM" | - | Done + Open WSM -> ShowShell | OK | |

### API endpoint index (old caller -> WinUI caller, verified by grep)

| Endpoint (method) | Old caller (app.js / setup.js) | WinUI caller | Status |
|---|---|---|---|
| GET /api/apps | refreshApps | Wsm.cs | OK |
| GET /api/apps/icon | iconUrl | Api.cs IconUrl | OK |
| POST /api/apps/launch | openApp | Actions.cs AppActions.Open | OK |
| POST /api/apps/check | openApp | Actions.cs | OK |
| POST /api/apps/install | installFile | Actions.cs InstallFile | OK |
| GET /api/apps/install/status | pollInstall | Actions.cs Watch | OK |
| POST /api/apps/add-builtin | addBuiltin | Actions.cs AddBuiltin | OK |
| POST /api/apps/remove | menu Uninstall | Actions.cs Remove | OK |
| POST /api/dialog/pick-app | addApp | Actions.cs:101 | OK |
| GET /api/vm/status | refreshRuntime | Wsm.cs | OK |
| POST /api/vm/start / sleep / stop | runtime panel | Wsm.cs | OK |
| GET /api/vm/profile | profiles | Desk.cs | OK |
| POST /api/vm/compact | free-space | Actions.cs Diagnostics.FreeUpSpace | OK |
| POST /api/vm/clone, /api/vm/activate | snapshots | SnapshotsSection | OK |
| GET /api/vms | snapshots | SnapshotsSection | OK |
| GET /api/provision/status | refreshRuntime | Wsm.cs | OK |
| GET /api/windows | refreshRuntime | Wsm.cs | OK |
| GET /api/system, /api/system/storage | perf, storage | Wsm.cs, StorageSection | OK |
| GET/POST /api/snapshots, GET /api/snapshots/space | snapshots | SnapshotsSection | OK |
| GET /api/update/status; POST /api/update/check, /install, /auto | updates | GeneralSection, Actions.cs Updates | OK |
| GET/POST /api/settings/gpu, resources, resource-profiles, ui-scale, host-usage, idle-shutdown, iconic-thumbnails, audio-input, native-resample, notifications, links, auto-start, desktop-hotkey, hotkeys | settings | respective pages | OK |
| POST /api/notify/test | notify-test | NotificationsSection | OK |
| GET /api/usb/devices; POST /api/usb/attach, /detach | USB | DevicesSection | OK |
| POST /api/fs/open | open-shared | FilesSection | OK |
| POST /api/diagnostics/export | export-report, setup failure | Actions.cs, SetupPage | OK |
| GET/POST /api/desktop | desktop | Desk.cs | OK |
| GET /api/net/status; POST /api/net/mode, /forward, /forward/remove, /test | network | NetworkSection | OK |
| GET/POST /api/share | share | FilesSection | OK |
| GET /api/files/status; POST /api/files/open, /start, /stop | files | FilesSection, Integration.cs | OK |
| GET /api/dev/status; POST /api/dev/refresh | developer | DeveloperSection, Integration.cs | OK |
| POST /api/terminal/open | ssh-open | Integration.cs OpenTerminal | OK |
| GET /api/clipboard | clipboard | FilesSection | OK |
| GET /api/session; POST /api/session/start, stop, show, settings, shortcut | full session | DesktopSection | OK |
| GET /api/setup/plan, /api/setup/progress; POST /api/setup/storage, /api/setup/begin | setup.js | SetupPage, MainWindow.StartAsync | OK |
