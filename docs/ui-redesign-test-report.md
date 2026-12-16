# UI redesign: test report

> Historical. This report is about the WebView2/HTML Manager (`src/wsm-manager`), which has since been removed; the
> Manager is now the WinUI 3 app ([ui-winui.md](ui-winui.md), [webview-removal-parity.md](webview-removal-parity.md)).

Branch `feature/ui-redesign`. Scope: `src/wsm-manager` only. No C++, installer or daemon
code changed. **Nothing here was run against a real daemon, WebView2, or a macOS VM.**
Per CONTRIBUTING.md this is a draft-level change until you test it live with a rebuilt
`WsmManager`.

## Verified in the mock (Edge headless, 1400x900 and 900x600, light and dark)

- Every screen and state renders: library (ready, empty, installing an app, resting, shut
  down, crashed, daemon offline, System Apps dialog, context menu), settings (three
  scroll positions, password form), wizard (welcome, resources, review with and without
  warnings, install at two stages, success, failure, daemon offline). Images:
  `docs/media/ui-redesign/` (plus `900x600/` and `forced-colors/`).
- `node tools/ui-mock/flows.mjs`: 29 of 29 checks pass. Covers: the wizard end to end;
  resources POSTed before `/api/setup/begin`; the poll surviving a daemon outage during
  install, showing "Lost contact", recovering, then reaching the success screen;
  failure screen with log path, Retry and diagnostic report; `#settings` deep link;
  switches; the `runtime-password:capabilities|get|set` bridge round trip; the in-page
  restart confirmation; Escape; app install progress tile; offline banner keeping the
  last app list.
- Audit (`AUDIT=only`): no text under 4.5:1 (3:1 for large text), no horizontal overflow,
  every control named, every image has alt, one `h1` per screen, across all screens in
  both schemes at 1400x900 and 900x600, at device scale 2, and under reduced motion.
  This is a computed-style audit, not a full axe run.
- Forced colors emulated for library, settings and resources: surfaces, selection and
  focus map to system colours.

## Mac desktop mode (added)

UI entry points, settings section and the missing-endpoint state are built against the
agreed `GET/POST /api/desktop` contract and stubbed in the mock (`desktop` and
`no-desktop` scenarios). **`src/wsm-runtime/src/wsmd.cpp` in this worktree has no
`/api/desktop` handler yet**, so nothing here ran against real code. Differences to watch:
the page treats 404, 405 and 501 as "not available"; it reads `ok:false` or an `error`
field as a failed change; it sends partial POST bodies (`{scale:"fill"}`) and expects the
full state back; monitor ids are matched to `monitor` as numbers; hotkeys are plain
strings like `Ctrl+Alt+M` that the page builds from key events (Win key as `Win`), so the
native side must parse that format. The overlay and tray menu are specs only.
Mock checks added to `flows.mjs`: open and back, scaling save, hotkey rebind, 404 state.

## Not verified (test these live)

- Real endpoints. The mock follows the handler code in `wsmd.cpp`, but I have not hit the
  daemon. Unchanged request shapes: every `fetch` and `postMessage` in the old JS is
  still made with the same path, method and body.
- **New request:** the wizard POSTs `/api/settings/resources` (`"<cpus> <memory_mib>"`)
  before `/api/setup/begin` when you change the defaults. Before a runtime exists I do
  not know whether the daemon accepts it. If it fails, setup continues and the install
  page says the defaults are used. Please confirm what happens on a fresh install.
- The frozen-wizard bug: I could not reproduce it. My hypothesis is that `poll()` had no
  error handling, so one failed `fetch` (for example while the daemon restarts) ended the
  polling loop for good. The new loop retries on every error, catches up when the window
  regains focus, and shows idle and offline states. Confirm with a real install.
- WebView2: transparent background, the Mica backdrop, drag and drop via
  `postMessageWithAdditionalObjects`, `confirm()` replacement dialogs, and
  `<dialog>` and `color-mix()` support on the WebView2 runtime version you ship.
- Real icon PNGs from `/api/apps/icon` (the mock serves SVG letters) and the 38 system
  app icons.
- 100 to 200 percent Windows DPI, high-contrast themes (not just forced-colors
  emulation), Narrator, and keyboard flows on a real window. Sizes are px, tested at
  device scale 2 only for overflow and contrast.
- Elapsed time after a page reload relies on `localStorage`; if WebView2 blocks it, the
  elapsed line is simply omitted.

## Findings for you

- `wsm_manager_launcher.cpp` always sets an immersive **dark** title bar and Mica. In
  Windows light mode the new light page will sit under a dark title bar. The page paints
  opaque surfaces so it reads correctly, but a small host change (read
  `AppsUseLightTheme`, set `DWMWA_USE_IMMERSIVE_DARK_MODE` and the caption colours to
  match) would complete the light theme. I did not touch C++.
- The old UI had no per-app memory or uptime data to show; the daemon exposes only VM
  state, working set, uptime, vCPUs, open window count and window titles, so per-app
  state is "Open" matched by window title, as before.

## Build and tests

- `cmake -S . -B build/ci -G "Visual Studio 17 2022" -A x64` and
  `cmake --build build/ci --config Release`: succeed. `src/wsm-manager` is not referenced
  by CMake; `packaging/build-release.ps1` copies the whole folder to `ui\`, so the new
  `icons.svg` ships automatically and `wsmd` serves it through its generic `/ui/` handler.
  `tools/` is not packaged.
- CTest: 5 of 7 pass. `wsm_core_tests` aborts (0xc0000409) during the live-hardware
  sections on this PC, and `wsm_runtime_storage_tests` needs 59.7 GB free on a drive
  that has 52 GB. No C++ changed, so neither relates to this branch; I did not run the
  base commit to confirm.

## Files changed

Modified: `src/wsm-manager/index.html`, `setup.html`, `app.js`, `setup.js`, `styles.css`.
Added: `src/wsm-manager/icons.svg`, `docs/ui-design.md`, `docs/ui-redesign-test-report.md`,
`docs/media/ui-redesign/**` (screenshots), `tools/ui-mock/{server,shots,flows}.mjs`,
`tools/ui-mock/README.md`. Unchanged: `wsm.png`, all C++, CMake, packaging. No fonts or
third-party code added, so `THIRD_PARTY_NOTICES.md` is unchanged.

DOM ids kept: all ids used by the old `app.js`, except `scrim` (the settings drawer is now a
page), and `rt-state`, `rt-mem`, `rt-meter` moved (side panel and Settings). Nothing in
`src/` or `tests/` outside the manager references UI ids.
