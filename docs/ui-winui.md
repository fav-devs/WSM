# WSM Manager UI (WinUI 3)

The Manager is a native WinUI 3 app (`src/wsm-manager-winui`, .NET 9, Windows App SDK 1.7, Windows Community
Toolkit `SettingsCard`/`SettingsExpander`). It is the only Manager: the old WebView2/HTML Manager (`src/wsm-manager`)
was removed; [webview-removal-parity.md](webview-removal-parity.md) maps every feature it had to the WinUI app.
Code layout, build and the startup switches: [src/wsm-manager-winui/README.md](../src/wsm-manager-winui/README.md).

## How it starts

- `bin\WsmManager.exe` (Start menu, desktop shortcut, tray, toasts, updater) is a small Win32 launcher with no
  window. It starts wsmd if needed, keeps one Manager per WSM root (a second start brings the open one forward),
  starts `bin\winui\WsmManagerWinUI.exe` and restarts wsmd while the Manager is open if it crashes (at most 3
  times a minute). Without the app it shows an error that says to repair WSM; there is no other UI.
- Switches: `--settings` (Settings), `--setup` (the wizard), `--snapshots` (Mac > Snapshots), `--page <name>` (a
  page, a former page's name such as `Network`, or `Page/section`; `src/wsm-manager-winui/NavMap.cs`), and
  `--screenshot <file.png>` (draws the page, saves it and exits; see `scripts/smoke-winui.ps1`).
- The app talks to wsmd only over `http://127.0.0.1:17421/api/*`. The runtime and full-session passwords never go
  over HTTP: the app reads and changes them through `bin\wsm_manager_bridge.dll`.
- The publish is self-contained (.NET and Windows App SDK runtimes in `bin\winui`, no trimming): nothing to install.

## Look and structure

PowerToys Settings is the model: a Windows 11 utility, not a web page.

- **Window:** Mica backdrop, content extended into a tall title bar with the app icon and name on the left and,
  centred, a settings search box (Ctrl+E) and the command palette button (Ctrl+K). Light, dark and high-contrast
  themes follow Windows; nothing forces a theme. Minimum 900 x 600 effective pixels, 1100 x 720 at first.
- **Navigation pane:** six pages, no groups: Apps (Apps and Developer tabs), Mac (Running, Desktop, Snapshots),
  Resources (Performance, Memory, Disk space), Files & Network (Files, Network, Links), Devices & Notifications,
  Settings (General, Mac, Configuration, with a search box). The pane ends with the runtime panel: status dot and
  state, Sleep/Wake and Shut down, memory meter (uptime and the resource profile in its tooltip). Hidden while the
  pane is compact.
- **Pages** (`PageShell`, `SectionPage`): a fixed page title (with at most a few buttons beside it) over one column of
  cards, 900 px wide at most, centred. No intro paragraph under the title. A page is made of sections (`SectionShell`:
  a subheading with its own buttons beside it), stacked with "jump to" links at the top, or as tabs on Apps. Old page
  names (`Network`, `Snapshots`, ...) still open their section: `--page`, search, Ctrl+K.
- **Cards:** one setting per `SettingsCard`: header and at most one short description line on the left, one control
  on the right. Related settings go in a `SettingsExpander`. Section headers are sentence case.
- **First-time setup** replaces the whole shell with the wizard (`SetupPage`).
- **Messages:** transient results are an `InfoBar` toast at the bottom (errors stay 7 s, others 4.2 s);
  state that lasts (Mac desktop open, restarting for a resource profile) is a banner above the page.
  One `ContentDialog` at a time (`Ui.ShowDialog` queues them); destructive confirmations default to Cancel.

## Rules kept from the web Manager

- **Status is never colour alone:** a badge has a glyph and a word ("Mounted", "Stopped"), the runtime dot has a
  label, a running app tile says "Open". Running/resting/fault keep distinct shapes where a glyph is drawn.
- **Copy:** short, specific, no marketing words, no emoji. Errors say what happened and what to do next. Estimates
  say "about" and come from the daemon; no remaining-time figure is invented. A page title, groups and rows with
  a title and at most one short line.
- **Type:** the system type ramp (Segoe UI Variable through the WinUI text styles: Title, Subtitle, BodyStrong, Body,
  Caption). Cascadia Mono / Consolas for paths, commands and passwords. Numbers that change use tabular figures.
- **Shape and spacing:** Windows 11 values: 4 px control radius, 8 px cards and dialogs, 4 px between cards,
  no gradients or glows. The only shadows are WinUI's own on flyouts, dialogs and toasts.
- **Motion:** WinUI's default transitions only; nothing loops except progress that means "work is happening"
  (indeterminate bars for downloads and copies that have no honest percent). Reduced motion follows Windows.
- **Missing features say so:** a daemon without an endpoint (404/405/501) shows "Not available"
  or a "Soon" tag on a disabled control, never a broken control.
- **Accessibility:** every icon-only button has an `AutomationProperties.Name` and a tooltip; status text uses live
  regions (`AutomationProperties.LiveSetting="Polite"`); everything is reachable by keyboard; the layout holds at
  900 x 600 and at 100 to 200 percent scaling.
- **Drag and drop:** a Mac app or installer (.dmg, .pkg, .zip, .app) dropped anywhere on the Manager installs; the
  Apps section draws a drop target, other pages and tabs switch to it to show the progress. wsmd checks the file.

## Mac desktop mode

Mac desktop is a second way to see macOS: the whole desktop in one Windows window or full screen, instead of one
window per app. It is an entry point (Apps header button, Mac > Desktop, tray, palette), not a buried setting.

- **Apps header:** "Open Mac desktop" beside "Install app". While the desktop is open the button reads "Back to app
  windows" and a banner on every page but Mac (whose Desktop section says so) says which monitor it is on and which shortcut switches back.
- **Desktop section (Mac page):** status card (open or closed, Mac screen size, window size, whether keys go to the Mac), then
  Display (monitor, scaling, window style, picture sharpness, hide the Windows cursor, match resolution) and
  Keyboard (Ctrl as Command, send system keys, the rebindable toggle shortcut with Turn off, the fixed release
  shortcut), then the macOS full session. Closed: choices are stored and applied on the next Open; open: each change
  is sent at once. Contract: `GET/POST /api/desktop`, `POST /api/settings/desktop-hotkey`.

### Overlay spec (native, in the desktop window)

A 40 px bar centred on the top edge, hidden until the pointer rests within 4 px of the edge for 250 ms; it slides in
over 120 ms and hides 1.5 s after the pointer leaves (instantly under reduced motion; it also opens with the release
hotkey). Left to right: Exit desktop, a scale-mode menu (Fit, Fill, Integer, 1:1, current one marked), Release
input (then "Capture input"), and the guest resolution as text. While input is captured the overlay takes no keys
except Esc, which closes it. High contrast uses system colours.

### Tray menu spec

Icon states: filled (running), ring (resting or shut down), diamond badge (needs attention). Menu, top to bottom:
status line (disabled item, e.g. "macOS running, 3.1 GB"); Pause or Resume; Open Mac desktop (checked when open;
"Back to app windows" then); separator; open apps, one item each; Open WSM; Snapshots; Settings; separator; Quit WSM
(asks first when apps are open; closes the Manager too). Items that don't apply are disabled, never hidden.

## Checking a change

- Off Windows: compile the C# against the real WinUI assemblies with the XAML compiler stubbed
  (`tests/manager-winui/check.sh` on branches that have it; needs the .NET 8 SDK or later).
- On Windows: `pwsh scripts\smoke-winui.ps1` (live wsmd) or `pwsh scripts\smoke-winui.ps1 -Mock ready`
  (`tools/mock-wsmd`, no Mac needed) starts the app, checks it stays up, and saves a PNG of every page. A page
  that fails is then tried one section at a time (`--isolate`), and the table shows the step the app was on
  (`<png>.progress.txt`) when it crashed without a reason.
