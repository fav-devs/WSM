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
- `Pages/`: Setup wizard, Apps, Desktop (with the full session), Files, Developer, Snapshots, Performance, Settings.

Developer and Snapshots are coming-soon rows in this app; the web Manager has the working Snapshots page.
