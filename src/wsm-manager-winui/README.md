# WSM Manager (WinUI 3)

Native Windows 11 version of the Manager, laid out like PowerToys Settings: `NavigationView`, Mica, title-bar search,
CommunityToolkit `SettingsCard`/`SettingsExpander` pages, light, dark and high-contrast themes, 900 x 600 minimum.
It is the only WSM Manager: the WebView2/HTML Manager (`src/wsm-manager`) was removed, see
`docs/webview-removal-parity.md` for where each of its features is here. It talks to wsmd on 127.0.0.1:17421 (`/api/*`).
Design rules: `docs/ui-winui.md`.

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

## Run

    WsmManager.exe [--settings | --setup | --snapshots | --page <name>] [--screenshot <file.png>]

`WsmManager.exe` (in `bin\`, no window of its own) starts wsmd, keeps one Manager per WSM root (a second start brings
the open one to the front), starts `bin\winui\WsmManagerWinUI.exe` with `WSM_ROOT` and the switches, and restarts
wsmd while the app is open if it crashes. If the app is missing or dies while starting, it shows an error that says to
repair WSM. `--winui`, `--webview`, `WSM_MANAGER_UI` and `runtime\config\manager-ui` are ignored now.

- `--page <name>`: a page tag or title (`Library`/`Apps`, `Settings`/`General`, `Desktop`, `Files`, `Network`,
  `Snapshots`, `Performance`, `Notifications`, `Links`, `Devices`, `Developer`, `Configuration`) or `Setup`.
  Without setup done, every page but Setup falls back to the wizard.
- `--screenshot <file.png>`: waits ~6 s for the page's data, saves the window content (RenderTargetBitmap, no title
  bar caption buttons) and exits: 0 saved, 2 unknown page, 3 crash (reason in `<file>.error.txt`), 4 no picture.
  `scripts/smoke-winui.ps1` runs it for every page, against the live wsmd or `tools/mock-wsmd` (`-Mock ready`).

## Layout

- `Api.cs`: HTTP client (one request at a time in wsmd, per-call timeouts), safe JSON readers, formatting.
- `Wsm.cs`: shared runtime state polled by `MainWindow` (runtime 2.5 s, host 5 s, apps 10 s), WSM root, settings store.
- `Desk.cs`: Mac desktop configuration (always sent whole: wsmd resets omitted fields), 409 `restart_required` confirm,
  resource profile restart tracking.
- `Actions.cs`: app open/install/remove and the install job poller, system apps, diagnostics, updates, Ctrl+K palette.
- `Bridge.cs`: P/Invoke to `wsm_manager_bridge.dll`.
- `App.xaml.cs`, `Shot.cs`: startup switches (`StartOptions`) and `--screenshot`.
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

Developer shows read-only Xcode, Command Line Tools, simulators and signing identities from inside macOS; WSM never starts macOS for it. Every POST body is written as plain UTF-8 JSON (`Api.Text`):
wsmd's JSON readers don't decode `\uXXXX`, which .NET's default encoder uses for `'`, `&`, `+` and non-ASCII text.
