# WSM Manager (WinUI 3)

Native Windows 11 version of the Manager, laid out like PowerToys Settings: `NavigationView`, Mica, title-bar search,
CommunityToolkit `SettingsCard`/`SettingsExpander` pages, light, dark and high-contrast themes, 900 x 600 minimum.
It is the only WSM Manager: the WebView2/HTML Manager (`src/wsm-manager`) was removed, see
`docs/webview-removal-parity.md` for where each of its features is here. It talks to wsmd on 127.0.0.1:17421 (`/api/*`).
Design rules: `docs/ui-winui.md`.

## WSM and macOS: one owner, one state

The Manager owns WSM. Pages never report connectivity themselves:

- `Lifecycle.cs` (no WinUI, unit-tested): `ServiceSupervisor` tells slow from gone by asking whether a `wsmd.exe`
  process exists. Running but not answering (timeouts, or refusals from a full accept queue, as under load while Xcode
  starts) is Busy: the last known state stays, the chip says "Mac is busy…", polls back off to 5 and 10 s, and only
  after 2 minutes does a calm banner offer Restart service. Gone: it is started again after 2, 4, 8, 16 and 30 s, and
  only after those 6 tries (about a minute) or a missing `wsmd.exe` does the error banner say what failed. `MacMachine` turns `/api/vm/status` plus what the user just asked
  for into Off / Starting (stage 1-3: starting the virtual machine, booting macOS, connecting to macOS) / Ready /
  Sleeping / Shutting down / Needs attention. `LifeView` gives the one chip and the one banner.
- `LifecycleHost.cs`: the app's copy (`Lifecycle.Service`, `Lifecycle.Mac`), the real `wsmd.exe` launcher, and the
  actions (start, sleep, shut down, restart macOS; restart the service; open `<root>\logs`). Any unanswered request
  checks on wsmd at once (`Api.Offline`), and a change sent while WSM starts waits for it (`Api.BeforeAction`).
- The status chip beside "WSM" in the title bar is the only status; its menu starts, sleeps, shuts down and restarts
  macOS. App tiles and "Open Mac desktop" start macOS when it is off ("Starting macOS…" on the tile or button). The Apps
  page shows the cached library (`%LOCALAPPDATA%\WSM\apps-cache.json`) before wsmd answers. A failed request while WSM
  is starting shows nothing (`Ui.Fail`): the chip and banner already do.
- `Events.cs` (unit-tested against a local HTTP server): wsmd pushes its state on `GET /api/events` (a `state` event when
  it changes, a `ping` every 2 s). While that stream is live the Manager doesn't poll for status; it polls again when
  the stream ends, goes quiet for 8 s or isn't there (an older wsmd). A ping whose status is over 10 s old means busy.
- The API token: every request carries `Authorization: Bearer <%LOCALAPPDATA%\WSM\api-token>`, which wsmd rewrites
  each time it starts (`ApiToken` in `Api.cs` reads it again when the file changes or wsmd answers 401). If wsmd still
  refuses it, the banner says so and offers Restart service. See docs/architecture.md, "Talking to wsmd".
- `SettingWriter.cs` (unit-tested): setting changes go out with a 30 s timeout, are sent again after 2 and 5 s while
  wsmd is busy, wait for it while it restarts, are kept and re-applied when it answers (newest value per endpoint), and
  are read back where the GET has the same fields. The title bar shows "Applying…" or "1 change waits for WSM"; a
  failure shows wsmd's own error or HTTP status. HTTP runs off the UI thread (`Api.Send`, `ConfigureAwait(false)`).
- `--state service-down|service-starting|service-busy|mac-off|mac-starting|ready|mac-attention` pins the chip and banner for a
  screenshot and never starts wsmd; `scripts/smoke-winui.ps1` takes one of each (`state-<name>.png`).
  `WSM_NO_SERVICE_AUTOSTART=1` stops the Manager from starting wsmd (the smoke script sets it with `-Mock`).

## Build

Needs the .NET 9 SDK (x64), nothing else:

    dotnet build -c Release -p:Platform=x64

or, to publish a self-contained copy next to `WsmManager.exe` (`build\native\bin\winui`):

    pwsh scripts\build-manager-winui.ps1

`cmake --build build\native` does the same (`WSM_BUILD_WINUI_MANAGER`, on by default; `-DWSM_BUILD_WINUI_MANAGER=OFF`
for a C++-only build such as CI). The publish is self-contained and untrimmed: the .NET and Windows App SDK runtimes are
in `bin\winui`, so the PC needs nothing installed.

The runtime and full-session passwords never go over wsmd's HTTP API (it answers any local page). They are read and
changed through `wsm_manager_bridge.dll`, a small C++ DLL built by CMake (`src/wsm-runtime/src/wsm_manager_bridge.cpp`). Without the DLL the password rows stay hidden.

## Check without Windows

    sh tests/manager-winui/check.sh

Compiles every `.cs` against the real WinUI and CommunityToolkit assemblies (from NuGet, as references only) with
the XAML compiler replaced by `tests/manager-winui/xaml_stubs.py`. That script declares the `x:Name` fields and
`InitializeComponent`, and subscribes each XAML event handler to its event, so C# errors, unknown names and wrong
handlers fail. It then runs the unit tests in `tests/manager-winui/unit`. It needs the .NET 8 SDK or later; the
XAML markup itself is only parsed, not compiled, so it doesn't replace a Windows build.

## Run

    WsmManager.exe [--settings | --setup | --snapshots | --page <name> [--isolate]] [--screenshot <file.png>]

`WsmManager.exe` (in `bin\`, no window of its own) starts wsmd, keeps one Manager per WSM root (a second start brings
the open one to the front), starts `bin\winui\WsmManagerWinUI.exe` with `WSM_ROOT` and the switches, and restarts
wsmd while the app is open if it crashes. If the app is missing or dies while starting, it shows an error that says to
repair WSM. `--winui`, `--webview`, `WSM_MANAGER_UI` and `runtime\config\manager-ui` are ignored now.

- `--page <name>`: anything `NavMap.Resolve` takes, any case: one of the six pages by tag or title (`Apps`, `Mac`,
  `Resources`, `FilesNetwork`/`Files & Network`, `DevicesNotifications`/`Devices & Notifications`, `Settings`), a
  former page by its old tag or title, which opens its page scrolled to (or tabbed to) its section (`Library`,
  `Developer`, `Running`, `Desktop`, `Snapshots`, `Performance`, `Memory`, `Files`, `Network`, `Links`, `Devices`,
  `Notifications`, `General`, `MacSettings`, `Configuration`; table below), `Page/section` (`Mac/desktop`,
  `Resources/storage`), or `Setup`. `--snapshots` is `Snapshots`, `--settings` is `Settings`. Without setup done,
  every page but Setup falls back to the wizard.
- `--screenshot <file.png>`: waits ~6 s for the page's data, saves the window content (RenderTargetBitmap, no title
  bar caption buttons), writes what was shown to `<file>.page.txt` (`Setup`, `Mac`, `Mac/snapshots`) and exits: 0
  saved, 2 unknown page, 3 crash (reason in `<file>.error.txt`; a section that threw while it was made, or a page
  that failed to load, is caught and named there, after the picture), 4 no picture. `<file>.progress.txt` lists the
  run's steps (`navigate Mac`, `make Mac/desktop`, `Mac/desktop shown`): after a native crash, which leaves no error
  file, its last line names the page or section being made.
  `scripts/smoke-winui.ps1` runs it for every page, against the live wsmd or `tools/mock-wsmd` (`-Mock ready`), and
  retries a page that fails one section at a time.
- `--isolate` (with `--page Page/section`): the page makes only that section, to tell which one fails.
- `WSM_MANAGER_TRACE=1`: the same steps also go to `<WSM root>\logs\manager-ui.log`, where caught failures always go
  (`Diag.cs`).

## Layout

- `Api.cs`: HTTP client (one request at a time in wsmd, per-call timeouts), safe JSON readers, formatting.
- `Wsm.cs`: shared runtime state polled by `MainWindow` (runtime 2.5 s, host 5 s, apps 10 s), WSM root, settings store.
- `Desk.cs`: Mac desktop configuration (always sent whole: wsmd resets omitted fields), 409 `restart_required` confirm,
  resource profile restart tracking.
- `Actions.cs`: app open/install/remove and the install job poller, system apps, diagnostics, updates, Ctrl+K palette.
- `Bridge.cs`: P/Invoke to `wsm_manager_bridge.dll`.
- `App.xaml.cs`, `Shot.cs`, `Diag.cs`: startup switches (`StartOptions`), `--screenshot`, and the steps and caught
  failures of showing a page (`progress.txt`, `logs\manager-ui.log`).
- `PageShell.cs`: the frame every page uses, after PowerToys Settings: a fixed page title (with optional buttons beside
  it) and a 900 px column of cards centered in the window. No intro blurb.
- `Visuals.cs`: `Badge` (colored status pill with a glyph), `MonitorPreview` (drawn monitor showing the Mac desktop's
  scaling and fullscreen state), the node and link pieces of the Network diagram, and `Note()`, which sets or clears a
  card's description.
- `MacApps.cs`: what the Running section and General's "WSM tools in macOS" row show, decided from wsmd's JSON. No
  WinUI in it, so `tests/manager-winui` unit-tests it on any OS.
- `Integration.cs`: Windows Terminal, the Mac Files provider and the developer tools check (shared by pages and Ctrl+K),
  `KeyCaps` (a shortcut drawn as keys) and the shortcut capture dialog. Key names follow wsmd's chord parser.
- `MainWindow.xaml`: title bar with the search box and a command palette button (Ctrl+K) centered on the window
  (passthrough regions, so they take clicks inside the drag area), and the navigation pane: six pages, no groups
  (Apps, with the count of installed apps; Mac, with the count of apps open in macOS; Resources; Files & Network;
  Devices & Notifications; Settings). The pane ends with a compact runtime panel (status, sleep/wake and shut down
  buttons, memory meter). Repair and bug report details live in Settings > General only. `MainWindow.Navigate(name)`
  takes any name `NavMap.Resolve` takes and `Section<T>()` returns a section of the page shown (Ctrl+K uses it to
  run Test connection or start the full session).
- `NavMap.cs` (no WinUI, unit-tested): the six pages and where each former page now lives; `Resolve` turns a new or
  old tag or title, or `Page/section`, into a page and section for `--page`, the tray, search, Ctrl+K and `Navigate`.
- `SectionPage.cs`, `SectionShell.cs`: the section framework. A page (`Pages/<Name>Page.xaml.cs`) derives from `SectionPage`
  and lists its sections in code; its `.xaml` is only a `<local:SectionPage x:Class=...>` root, but it must exist:
  `Frame.Navigate` creates pages through the XAML type information, which lists only types that appear in XAML, so a
  code-only page crashes `Navigate` natively (0xC0000005; the unit tests check every host page has its XAML). Sections: stacked in one scrolling column with "jump to" links (every section is shown,
  and polls, while the page is), or as tabs (`Apps`: the apps grid scrolls by itself; only the picked tab is shown).
  `ShowSection(key)` brings a section into view or picks its tab. Each section (`Sections/<Name>Section.xaml(.cs)`) is
  a former page as a `UserControl` with `ISection.Shown()/Hidden()` in place of `OnNavigatedTo/From`, inside a
  `SectionShell` (its old page title as a subheading, its buttons beside it). Settings has a search box over every
  setting of its sections.
- `Pages/`: the six host pages and the Setup wizard (`SetupPage`, the first-run flow, not in the pane).
- `Sections/`: the former pages:

  | Page (tag) | Section (key) | Was |
  | --- | --- | --- |
  | Apps (`Apps`), tabs | Apps (`apps`), Developer (`developer`) | `Library`, `Developer` |
  | Mac (`Mac`) | Running (`running`), Desktop (`desktop`), Snapshots (`snapshots`) | `Running`, `Desktop`, `Snapshots` |
  | Resources (`Resources`) | Performance (`performance`), Memory (`memory`), Disk space (`storage`) | `Performance`, `Memory`, General's Storage card |
  | Files & Network (`FilesNetwork`) | Files (`files`), Network (`network`), Links (`links`) | `Files`, `Network`, `Links` |
  | Devices & Notifications (`DevicesNotifications`) | Devices (`devices`), Notifications (`notifications`) | `Devices`, `Notifications` |
  | Settings (`Settings`), searchable | General (`general`), Mac (`mac`), Configuration (`configuration`) | `Settings` (General), `MacSettings`, `Configuration` |

  Apps (`LibrarySection`: the shelf, install, updates in `LibrarySection.Updates.cs`; drop a Mac app on it to
  install). General (`GeneralSection`, with the "WSM tools in macOS" row). Running (every app open in macOS: Show,
  Hide, Quit, Dock badges, and the WSM Companion log; polled every 3 s while shown). Desktop (with the full session).
  Memory (`MemorySection`, model in `Memory.cs`: adaptive memory on/off, the ceiling slider, how Windows takes memory
  back, Check now, live numbers and a 10-minute chart from `/api/vm/status`, the status line, and Advanced settings set
  in macOS through `wsmg settings`; docs/adaptive-memory.md). Mac settings (`MacSettingsSection`: the Mac's own WSM
  switches and checks from `wsmg settings`, built from the list the Mac sends, docs/wsm-menu.md; Visual effects (Liquid
  Glass and transparency) in macOS and its simulators, `Glass` in `MacSettings.cs`, the "transparency" key of
  `/api/settings/macos` (on = full, off = reduced), with a pros-and-cons dialog before every change; and System
  Integrity Protection in the macOS VM, `Sip` in `MacSettings.cs`, from `/api/settings/macos`, with a pros-and-cons
  dialog before every change and once until it is chosen; the two switches post to the same endpoint under their own
  `SettingWriter` keys, so one never replaces the other).

Devices (`DevicesSection.Virtual.cs`) adds the virtual devices shared with Windows (docs/virtual-devices.md): WSM
Speakers/Microphone with Windows device pickers, the webcam (USB webcam or camera extension), controllers/keyboards/mice
rules, Wi-Fi status, and "Devices for macOS only" (the dedicated USB flow with its warnings and remembered choices). It
is hidden on a wsmd without `/api/settings/devices`, and the older "Coming soon" webcam card shows instead.

Developer shows read-only Xcode, Command Line Tools, simulators and signing identities from inside macOS; WSM never starts macOS for it. Every POST body is written as plain UTF-8 JSON (`Api.Text`):
wsmd's JSON readers don't decode `\uXXXX`, which .NET's default encoder uses for `'`, `&`, `+` and non-ASCII text.
