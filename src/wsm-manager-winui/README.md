# WSM Manager (WinUI 3)

Native Windows 11 version of the Manager, laid out like PowerToys Settings: `NavigationView`, Mica, title-bar search,
CommunityToolkit `SettingsCard`/`SettingsExpander` pages, light, dark and high-contrast themes, 900 x 600 minimum.
It talks to wsmd on 127.0.0.1:17421 through the same endpoints as the web Manager in `src/wsm-manager`, which stays the
feature reference.

## Build

Needs the .NET 9 SDK (x64), nothing else:

    dotnet build -c Release -p:Platform=x64

or, to publish a self-contained copy next to `WsmManager.exe` (`build\native\bin\winui`):

    pwsh scripts\build-manager-winui.ps1

CMake can do the same with `-DWSM_BUILD_WINUI_MANAGER=ON` (off by default, so a C++-only build doesn't need .NET).

The runtime and full-session passwords never go over wsmd's HTTP API (it answers any local page). They are read and
changed through `wsm_manager_bridge.dll`, a small C++ DLL built by CMake from the same code the WebView2 launcher runs
in-process (`src/wsm-runtime/src/wsm_manager_bridge.cpp`). Without the DLL the password rows stay hidden.

## Run

    WsmManager.exe --winui

`WsmManager.exe` starts wsmd, then starts `bin\winui\WsmManagerWinUI.exe` (passing `WSM_ROOT`, `--settings`, `--setup`)
and keeps watching wsmd until the app closes. `WSM_MANAGER_UI=winui` or a `runtime\config\manager-ui` file containing
`winui` do the same; `--webview` forces the WebView2 window. If the WinUI app is missing or crashes while starting, the
WebView2 window opens as before.

## Layout

- `Api.cs`: HTTP client (one request at a time in wsmd, per-call timeouts), safe JSON readers, formatting.
- `Wsm.cs`: shared runtime state polled by `MainWindow` (runtime 2.5 s, host 5 s, apps 10 s), WSM root, settings store.
- `Desk.cs`: Mac desktop configuration (always sent whole: wsmd resets omitted fields), 409 `restart_required` confirm,
  resource profile restart tracking.
- `Actions.cs`: app open/install/remove and the install job poller, system apps, diagnostics, updates, Ctrl+K palette.
- `Bridge.cs`: P/Invoke to `wsm_manager_bridge.dll`.
- `PageShell.cs`: the frame every page uses, after PowerToys Settings: a fixed page title (with optional buttons beside
  it) and a 900 px column of cards centered in the window. No intro blurb.
- `Visuals.cs`: `Badge` (colored status pill with a glyph), `MonitorPreview` (drawn monitor showing the Mac desktop's
  scaling and fullscreen state), the node and link pieces of the Network diagram, and `Note()`, which sets or clears a
  card's description.
- `Integration.cs`: Windows Terminal, the Mac Files provider and the developer tools check (shared by pages and Ctrl+K),
  `KeyCaps` (a shortcut drawn as keys) and the shortcut capture dialog. Key names follow wsmd's chord parser.
- `MainWindow.xaml`: title bar with the search box and a command palette button (Ctrl+K) centered on the window
  (passthrough regions, so they take clicks inside the drag area), and the navigation pane: Apps and General; a Mac
  group (Desktop, Files, Network, Snapshots, Performance); an Integration group (Notifications, Links, Devices);
  Developer. The pane ends with a compact runtime panel (status, sleep/wake and shut down buttons, memory meter).
  Repair and bug report details live on General only.
- `Pages/`: Setup wizard, Apps, General (`SettingsPage`), Desktop (with the full session), Files, Network, Snapshots,
  Performance, Developer, Notifications, Links, Devices.

Devices (`DevicesPage.Virtual.cs`) adds the virtual devices shared with Windows (docs/virtual-devices.md): WSM
Speakers/Microphone with Windows device pickers, the webcam (USB webcam or camera extension), controllers/keyboards/mice
rules, Wi-Fi status, and "Devices for macOS only" (the dedicated USB flow with its warnings and remembered choices). It
is hidden on a wsmd without `/api/settings/devices`, and the older "Coming soon" webcam card shows instead.

Developer shows read-only Xcode, Command Line Tools, simulators and signing identities from inside macOS; WSM never starts macOS for it. Every POST body is written as plain UTF-8 JSON (`Api.Text`):
wsmd's JSON readers don't decode `\uXXXX`, which .NET's default encoder uses for `'`, `&`, `+` and non-ASCII text.
