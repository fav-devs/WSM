# Merge plan: feature/all into main, in 30 reviewable units

This branch (`merge/plan`) holds only this file. It describes the `merge/NN-*` branches. Together they carry
`feature/all` into `main` in 30 steps, each one a feature or fix with its tests and docs. `feature/all` itself was
neither rewritten nor force-pushed, nothing was pushed to `main`, and no pull requests were opened.

## At a glance

- **Range.** `main` `92e4b99a7` .. `feature/all` `e5a2828fd`, which includes the Bluetooth work. It holds **371 commits plus
  54 merge commits** (about 1,180 files, +133k / −3.5k lines), not the "about 63" first estimated. The local copy of
  `feature/all` was behind `origin/feature/all`; it was fast-forwarded only, never rewritten.
- **Split point.** The split covers `feature/all` at `e5a2828fd`, as it was when this work started. `feature/all` has
  moved on since (now `668f3d5d9`): 27 newer commits, mostly Bluetooth follow-ups, `wsm build`, keep-awake leases
  and `wsm sim`. They are **not** in any unit; see "Newer commits on feature/all" at the end.
- **30 units, not 24.** With six times the expected commits, 24 units would have meant several units of 60+
  commits mixing unrelated features. 30 keeps each unit to one feature area. The largest by files are 13 (138 files),
  15 (101), then 12, 22 and 19 (85–88).
- **Every commit is accounted for.** Each of the 371 commits is in exactly one unit, or in the held-back list below.
  The merge commits are not replayed: their resolutions are part of the content (see "How the branches are built").
- **The branches form a stack.** Each `merge/NN` branch is based on the one before it (`merge/01` on `main`). The
  units are not independent: every unit after 01 changes files that an earlier unit also changed (see "Shares files
  with" for each unit). Separate branches off `main` would each have needed conflict resolution again at merge time. In
  a stack, every branch's diff against its parent is exactly one unit, and merging them in order has no conflicts.
- **End state.** The tree of the last unit (`merge/30-bluetooth`) equals `feature/all` minus the held-back material
  below, plus the "split fix-ups" listed at the end.
- **Tests.** Every unit was checked on its own (Linux):
  - the repository's Linux test suites, as an unprivileged user as in CI;
  - the repository's doc-link checker;
  - a MinGW-w64 cross-build of the native code, standing in for MSVC.

  **No MSVC build was run.** MSVC cannot run here, and this session's GitHub token cannot start the repository's
  Actions workflow. The real Windows build is the repository's own CI (`windows-2022`, Visual Studio 2022). It runs
  on every pull request into `main`, or by hand on any `merge/*` branch: Actions → WSM CI → Run workflow.

## How to merge

> **Outdated branches on the remote: ignore or delete them.** An earlier numbering left six branches on GitHub:
> `merge/23-wsmd-api-lifecycle`, `merge/24-mac-mode-presenter`, `merge/25-window-mode`, `merge/27-loopback-wake`,
> `merge/28-wsm-agent-binary` and `merge/29-host-resources-idle`. They are superseded by the branches in the table
> below. This session cannot delete remote branches, so remove them by hand.


1. Merge in numeric order: `merge/01-*`, then `merge/02-*`, and so on. A unit cannot go in before the ones below it.
2. For each unit, open a pull request from `merge/NN-*` into `main`. Once the previous units are in `main`, the PR shows
   only that unit's changes.
3. Merging with **"Create a merge commit"** or a fast-forward keeps the next branch's PR clean. If a unit is
   **squash- or rebase-merged**, move the next branch onto the new `main` before opening its PR. Use the previous
   unit's branch as the old base:

   ```
   git fetch origin
   git rebase --onto origin/main origin/merge/<NN-1>-<name> merge/<NN>-<name>
   ```

   Then push that one `merge/*` branch with `--force-with-lease`.
4. Each unit has one main commit. Its files are as on `feature/all`, except files that later units also change: those
   carry only the changes of this unit and the ones before it. Where needed a unit has a second commit,
   **"Unit NN: split fix-ups (not on feature/all)"**, that lists and explains every change made only for the split.

## Units

Column key:
- Files: added / modified / deleted against the previous unit.
- MinGW: new compile errors beyond the known MinGW-only ones.
- Docs: the doc-link checker.
- Suites: the Linux test suites present in that unit; suites the unit does not have yet are not listed.

| # | Branch | Unit | Commits | Files | Lines | MinGW | Docs | Linux suites |
|---|---|---|---|---|---|---|---|---|
| 01 | `merge/01-winshot-capture` | Per-window capture: wsm_winshot helper, WinshotClient, Unicode/IME text and closed-loop window sizing | 9 | +14 ~8 −0 | +2793 −80 | pass | pass | installer pass |
| 02 | `merge/02-desktop-mode` | Desktop mode: the whole macOS screen in one Windows window, sharp resampling, resource profiles | 6 | +17 ~18 −0 | +3918 −22 | pass | pass | installer pass |
| 03 | `merge/03-wsmfs-cloud-files` | wsmfs: Mac guest files in Windows Explorer over SFTP and the Cloud Files API | 5 | +17 ~2 −0 | +2871 −0 | pass | pass | installer pass |
| 04 | `merge/04-brand-icons` | New WSM logo and multi-resolution icons everywhere | 9 | +14 ~19 −1 | +881 −68 | pass | pass | installer pass |
| 05 | `merge/05-gpu-selection` | GPU selection, Vulkan probe in a child process, AMD diagnosis and rebased QEMU patches | 9 | +10 ~9 −0 | +2583 −29 | pass | pass | installer pass |
| 06 | `merge/06-full-session` | Full session: sign in to a whole Mac session from Windows | 7 | +12 ~11 −0 | +1839 −9 | pass | pass | installer pass |
| 07 | `merge/07-networking` | Networking: bridged LAN card, wsm-netbridge, port forwards and wsm net | 6 | +9 ~8 −0 | +1863 −4 | pass | pass | installer pass |
| 08 | `merge/08-snapshots` | Restore points, clones, VM switch and backups outside the PC | 11 | +10 ~8 −0 | +2805 −8 | pass | pass | installer pass |
| 09 | `merge/09-notify-links` | Notifications and link handoff between macOS and Windows (host and guest) | 17 | +67 ~11 −0 | +7691 −9 | pass | pass | guest pass installer pass |
| 10 | `merge/10-guest-provisioning` | Guest provisioning: unattended TCC grants, first-boot daemon, Recovery stager, guest test suite in CI | 8 | +34 ~6 −0 | +2941 −18 | pass | pass | guest pass installer pass |
| 11 | `merge/11-shell-integration` | Shell integration: tray, global hotkeys, thumbnails, window chrome, fractional DPI, drag and drop, audio | 10 | +28 ~11 −0 | +2861 −77 | pass | pass | guest pass installer pass |
| 12 | `merge/12-winui-manager` | WinUI 3 Manager replaces the WebView2 Manager | 29 | +61 ~21 −6 | +7862 −2242 | pass | pass | guest pass installer pass |
| 13 | `merge/13-wsmfile-app-library` | wsm.toml (Wsmfile) configuration and the Mac app library | 11 | +126 ~12 −0 | +10222 −11 | pass | pass | guest pass winstub pass installer pass |
| 14 | `merge/14-native-storage-wsm-fs` | Native storage: wsm-fs (kext + wsm-fs-pci), virtio-fs study, shares and drives mode | 30 | +68 ~3 −0 | +12229 −8 | pass | pass | guest pass winstub pass installer pass |
| 15 | `merge/15-guest-bundle-companion` | Guest bundle (wsmg), Mac running-apps mirroring, WSM Companion, clipboard, drag-out, download progress | 34 | +66 ~35 −0 | +12596 −129 | pass | pass | guest pass hostmodel pass winstub pass winui pass installer pass |
| 16 | `merge/16-mac-shell-agents` | The Mac's command line, AI agents and the MCP server | 9 | +15 ~23 −0 | +5067 −22 | pass | pass | guest pass hostmodel pass winstub pass winui pass installer pass |
| 17 | `merge/17-wsmg-settings-menu` | WSM menu on the Mac: wsmg settings, toggle menu, session menu and /api/guest/settings | 9 | +7 ~29 −0 | +1782 −39 | pass | pass | guest pass hostmodel pass winstub pass winui pass installer pass |
| 18 | `merge/18-wsm-bus` | WSM bus: wire contract, QEMU wsm-bus-pci, WsmBus.kext and host library | 6 | +34 ~2 −0 | +5217 −0 | pass | pass | guest pass hostmodel pass bus pass winstub pass winui pass installer pass |
| 19 | `merge/19-virtual-devices` | Virtual devices over the WSM bus: audio, camera, input, dedicated USB, Wi-Fi status, Devices page | 23 | +58 ~27 −0 | +10782 −32 | pass | pass | guest pass hostmodel pass bus pass winstub pass winui pass installer pass |
| 20 | `merge/20-window-placement` | Window placement: Accessibility placement, Snap and Maximize, owned windows, per-window positions | 12 | +7 ~17 −0 | +1237 −91 | pass | pass | guest pass hostmodel pass bus pass winstub pass winui pass installer pass |
| 21 | `merge/21-docs-and-updater` | Documentation set and README rewrite; updater follows fav-devs/WSM releases | 2 | +8 ~21 −0 | +1176 −208 | pass | pass | guest pass hostmodel pass bus pass winstub pass winui pass installer pass |
| 22 | `merge/22-adaptive-memory` | Adaptive memory: balloon, wsm-memd, policy engine, Memory page | 27 | +27 ~61 −0 | +9129 −93 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass |
| 23 | `merge/23-mac-mode-presenter` | Mac Mode: independent-flip / exclusive-fullscreen desktop present path | 3 | +1 ~11 −0 | +431 −9 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass |
| 24 | `merge/24-window-mode` | Window mode: resize grips, LZ4 frames, window pictures over the WSM bus, ScreenCaptureKit streaming | 10 | +14 ~30 −0 | +3950 −279 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass |
| 25 | `merge/25-wsmd-api-lifecycle` | wsmd lifecycle and API: WinUI Manager owns WSM, access token, event stream, single instance | 10 | +10 ~57 −0 | +4471 −1549 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |
| 26 | `merge/26-canvas-multi-display` | Canvas display (window mode, step B), traffic lights and real multi-display Desktop mode | 21 | +22 ~49 −0 | +6923 −372 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |
| 27 | `merge/27-host-resources-idle` | Host governor and idle pause / idle shutdown | 10 | +0 ~9 −0 | +164 −31 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |
| 28 | `merge/28-loopback-wake` | Loopback tunnels and wake on connect (Tailscale wake gateway) | 14 | +5 ~15 −0 | +1214 −14 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |
| 29 | `merge/29-wsm-agent-binary` | Guest: one signed wsm-agent executable for every TCC-holding module | 2 | +1 ~29 −0 | +544 −217 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |
| 30 | `merge/30-bluetooth` | Bluetooth as a shared virtual controller | 7 | +16 ~11 −0 | +4930 −63 | pass | pass | guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass |

Failures in the table, by check:
- winstub: units 25, 26, 27, 28, 29, 30

## Unit details

### 01. Per-window capture: wsm_winshot helper, WinshotClient, Unicode/IME text and closed-loop window sizing

- Branch `merge/01-winshot-capture` at `04cd5c601`, based on `main`: 2 commit(s) on top of it.
- Changes against the previous unit: 14 added, 8 modified, 0 deleted files (+2793 −80 lines).
- Shares files with earlier units: none (main only).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: The guest half (wsm_winshot.m, Objective-C) is not compiled here: no macOS. Closed-loop window sizing needs a running VM.
- Tests: MinGW compile proxy 33 objects and 16 binaries built, no new errors (expected MinGW-only failures: 1); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `084db51` Add wsm_winshot per-window capture helper and design note (untested in guest)
- `c0b7c9f` Add wsm_winshot serve/bench, LaunchAgent plist, opt-in WinshotClient (WSM_WINSHOT=1)
- `25a0d43` wsm_winshot v2: memcmp change detection, raw pixel access, partial frames; hardened WinshotClient with decoder and unit test
- `2e86e11` Fix WinshotClient never creating slots (nothing was ever served); log per-window path and reasons; add client and 4.9 MB decoder tests
- `9bca999` Forward Unicode/IME text: VK_PACKET/WM_CHAR/WM_IME_CHAR -> on_text, US key mapping + helper TYPE command; --sckstream prototype backend
- `828d90b` Add Windows integration roadmap; document text input, sckstream, geometry; fix weak self in stream blocks
- `d3f16c9` Per-window capture on by default (WSM_WINSHOT=0 disables)
- `7907c70` wsm_winshot: adaptive polling backs off while windows are static
- `21875b5` Window resize: closed-loop Mac window sizing, snap/maximize sync, loop guard, limits and letterbox

</details>

### 02. Desktop mode: the whole macOS screen in one Windows window, sharp resampling, resource profiles

- Branch `merge/02-desktop-mode` at `798456eaf`, based on `merge/01-winshot-capture`: 2 commit(s) on top of it.
- Changes against the previous unit: 17 added, 18 modified, 0 deleted files (+3918 −22 lines).
- Shares files with earlier units: 01 (10 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Renderer, input, hotkey and tray need Windows plus a VM to check. Fix-up: one missing standard include in a test.
- Tests: MinGW compile proxy 40 objects and 22 binaries built, no new errors (expected MinGW-only failures: 1); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `5284536` Mac Desktop mode: full macOS screen in one Windows window (renderer, input, API, hotkey, tray, CLI, guest Dock script, docs, tests)
- `b76a414` Add Mac desktop mode entry points, settings and specs to the Manager UI
- `9e7ffba` Resource profiles: optional lean/desktop CPU+memory at cold starts, restart-for-desktop flow, Manager UI, handle-inheritance fix
- `84afd92` Desktop mode: sharp resampling (bicubic/Lanczos + sharpen), fullscreen toolbar, Esc-hold exit, monitor picker and span
- `25ebed4` Desktop: guest display script, Manager picture-sharpness setting, docs, evidence tool
- `bace5ae` Fullscreen test: click the zoom button (it acts on release)

</details>

### 03. wsmfs: Mac guest files in Windows Explorer over SFTP and the Cloud Files API

- Branch `merge/03-wsmfs-cloud-files` at `be05e6a5a`, based on `merge/02-desktop-mode`: 1 commit(s) on top of it.
- Changes against the previous unit: 17 added, 2 modified, 0 deleted files (+2871 −0 lines).
- Shares files with earlier units: 02 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: provider.cpp and sync_root.cpp use the Cloud Files API (cfapi.h), which MinGW does not ship: only MSVC compiles them.
- Tests: MinGW compile proxy 46 objects and 24 binaries built, no new errors (expected MinGW-only failures: 3); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `9534cc7` Add wsmfs SFTP v3 client, Mac/Windows name mapping and tests
- `0d86c31` Add wsmfs: Mac guest files in Windows Explorer via SFTP and the Cloud Files API
- `18de185` wsmfs: list the guest root without READDIR and skip WebDAV-mount links
- `4d48930` wsmfs: poll every populated folder each tick (budgeted), fixing 60 s latency for new files
- `48f30cf` wsmfs: deleting an out-of-date placeholder no longer deletes a newer Mac file

</details>

### 04. New WSM logo and multi-resolution icons everywhere

- Branch `merge/04-brand-icons` at `3513d1b6c`, based on `merge/03-wsmfs-cloud-files`: 2 commit(s) on top of it.
- Changes against the previous unit: 14 added, 19 modified, 1 deleted files (+881 −68 lines).
- Shares files with earlier units: 02 (3 files), 03 (1 file).
- Risks and notes: Deletes assets/brand/wsm-source.webp, as feature/all does. The logo explorations are held back, but tools/brand/build.mjs keeps its `candidates` mode, which reads the held-back candidates.html. Fix-up: one missing standard include in a test.
- Tests: MinGW compile proxy 49 objects and 26 binaries built, no new errors (expected MinGW-only failures: 3); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `7f37a22` New WSM logo: stacked-windows app icon, ico, tray artwork and brand tooling
- `241f267` Add multi-resolution icon builder (Lanczos, linear light, premultiplied) with tests
- `5091600` Guest: keep full-size (1024 px) app icons, add wsm-icon-masters.sh
- `b07c437` Use multi-resolution icons everywhere: installer, icns import, window icons per DPI, Manager size variants
- `fcc1fe9` Add wsm_icon_regen migration tool
- `aa77372` Guest icon masters: resolve symlinked app paths (no shortcut-arrow badge); regen tool fixes
- `c12ce64` docs: before/after icon evidence
- `71962fd` ui-mock: always remove the Chromium temp profile (shared launcher, exit/signal handlers, stale sweep)
- `a9470b6` brand tool: use shared launcher cleanup

</details>

### 05. GPU selection, Vulkan probe in a child process, AMD diagnosis and rebased QEMU patches

- Branch `merge/05-gpu-selection` at `f719208c7`, based on `merge/04-brand-icons`: 1 commit(s) on top of it.
- Changes against the previous unit: 10 added, 9 modified, 0 deleted files (+2583 −29 lines).
- Shares files with earlier units: 02 (3 files), 04 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: host_probe.cpp (Vulkan probe) opens a std::ifstream from a std::wstring, an MSVC extension, so MinGW does not compile it. The rebased QEMU patches are only checked by rebuilding QEMU. The AMD logs are held back (personal paths).
- Tests: MinGW compile proxy 50 objects and 12 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `d08b1e0` AMD GPU: diagnosis (device lost on first draw), GPU selection setting (experimental) + tests, docs
- `605e19a` wsmd: Vulkan probe in a child process (AMD driver crash), DXGI adapter list, Manager GPU picker, wsmd watchdog
- `a28026d` docs: AMD upstream issue targets steelbrain/reims-vgpu (same fault as #173/#216)
- `166b992` docs: AMD fault is upstream metal2vulkan speculative-load bug, fixed in 7a066a4b8
- `f0630a9` docs: AMD verified working on the newer upstream runtime (nightly e32ef4a)
- `d6174c3` packaging: WSM QEMU patches rebased onto qemu-reims-vgpu e887a6a (newer reims-vgpu with the AMD fix)
- `aaeafe5` docs: clone test results for the rebuilt QEMU (AMD and 3060), wsm-fs on AMD
- `a3cf1d1` real-mac-amd: deploy/rollback scripts (dry-run tested), balloon findings on the new stack
- `e4cf49f` GPU probe: a probe child never starts another (the core test ran itself hundreds of times over)

</details>

### 06. Full session: sign in to a whole Mac session from Windows

- Branch `merge/06-full-session` at `969a935ab`, based on `merge/05-gpu-selection`: 1 commit(s) on top of it.
- Changes against the previous unit: 12 added, 11 modified, 0 deleted files (+1839 −9 lines).
- Shares files with earlier units: 05 (4 files), 02 (3 files), 04 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: No automated test here: a whole-session sign-in needs a VM.
- Tests: MinGW compile proxy 57 objects and 12 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `61c1f10` Full session: pure logic (account naming, password generation, settings, state machine), DPAPI secret, controller with fake-guest tests, guest account script and session helper
- `dd2c2ba` Full session: daemon wiring (API, tray, Start menu shortcut, CLI), rootless machinery suspend, idle gates
- `f00ce77` Full session: Manager card (start/stop, sign-in mode, account, reveal password, options), ui-mock scenario and flows, docs
- `61fbef4` Full session: Manager reveals the password natively (DPAPI), never through the HTTP API
- `7863911` Full session: docs record the live findings
- `bd4ea34` Full session: record the live return trip
- `183352c` Full session: also skip the idle-shutdown branch while a session runs

</details>

### 07. Networking: bridged LAN card, wsm-netbridge, port forwards and wsm net

- Branch `merge/07-networking` at `2a47bed20`, based on `merge/06-full-session`: 2 commit(s) on top of it.
- Changes against the previous unit: 9 added, 8 modified, 0 deleted files (+1863 −4 lines).
- Shares files with earlier units: 06 (4 files), 05 (2 files).
- Risks and notes: The bridged LAN card and wsm-netbridge need administrator rights and a real network adapter.
- Tests: MinGW compile proxy 60 objects and 14 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `0e9bbc8` Networking: pure logic for LAN card, MAC-NAT frame translation, port forwards, mode state machine, with tests
- `9596b9c` wsm-netbridge: user-space Npcap forwarder between QEMU's dgram netdev and a PC adapter (Ethernet pass-through, Wi-Fi MAC translation)
- `c319465` Networking: NetworkService (adapters, forwards over QMP, LAN card args, netbridge lifecycle, connection test), /api/net/*, wsm net CLI
- `134e95e` Settings > Network UI, UI mock + flows + screenshots, one-time Windows setup script, guest network setup script
- `25a3f20` docs/networking.md, release packaging includes wsm-netbridge, real QMP hostfwd replies in tests
- `a9b934d` Installer: treat a running wsm-netbridge.exe like the other WSM processes

</details>

### 08. Restore points, clones, VM switch and backups outside the PC

- Branch `merge/08-snapshots` at `a32d8f8ee`, based on `merge/07-networking`: 1 commit(s) on top of it.
- Changes against the previous unit: 10 added, 8 modified, 0 deleted files (+2805 −8 lines).
- Shares files with earlier units: 07 (5 files), 06 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Gets src/wsm-runtime/include/wsm/mini_json.hpp from unit 09's 1541e4b: backup_export.hpp includes it.
- Tests: MinGW compile proxy 64 objects and 16 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: installer pass.

<details><summary>Source commits (feature/all)</summary>

- `09b9e49` Restore points: pure logic (naming, retention, space math, journal recovery, vm.toml retarget) and tests
- `65c4df7` SnapshotManager: offline restore points (qcow2 internal snapshots + firmware sidecars), clones, VM switch, journal recovery; integration test on scratch qcow2
- `a1d9366` Daemon API, CLI and hooks for restore points, clones and active-VM switch
- `aa11fb5` Fix escapes; daemon and CLI build
- `30f2fff` Manager UI: Snapshots & backups settings section; ui-mock scenarios, flows and screenshots
- `f20bfb4` docs/snapshots.md
- `45a4c60` Backups outside the PC: export/import of a restore point (manifest + SHA-256, resumable), wsm snapshot export/import, Snapshots page UI, tests on scratch qcow2 images
- `5aaf213` Backup import: refuse a disk that names a backing or external data file
- `5e05162` Restore: retention after a restore keeps the "Before restore" safety point
- `b53317d` Failed restore check no longer blocks the Mac; stale password gets a true error; full session never takes over another account
- `11269d5` Runtime password: use dscl -passwd with the old password (macOS 26 refuses the root form for SecureToken accounts)

</details>

### 09. Notifications and link handoff between macOS and Windows (host and guest)

- Branch `merge/09-notify-links` at `ab07bc4e5`, based on `merge/08-snapshots`: 2 commit(s) on top of it.
- Changes against the previous unit: 67 added, 11 modified, 0 deleted files (+7691 −9 lines).
- Shares files with earlier units: 08 (4 files), 06 (3 files), 01 (1 file), 02 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `docs/windows-integration-roadmap.md`, `src/wsm-runtime/src/wsm_cli.cpp`, `tests/CMakeLists.txt`.
- Risks and notes: The Link Router app is Objective-C (not compiled here). Fix-up: tests/guest/mock/plutil is added as 5a359a4 left it. On feature/all that mock is created by unit 10's d393c4c, but this unit's tests use it.
- Tests: MinGW compile proxy 66 objects and 17 binaries built, no new errors (expected MinGW-only failures: 5); doc links pass; suites: guest pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `1541e4b` Notifications and link handoff: pure logic (mini json, notify rules, URL allowlist, gates) with tests
- `d222a0a` Notifications and URL handoff: toast service, protocol handlers, daemon API, wsm notify/open-url/links, Manager settings UI
- `d41ad0e` Notifications and links: mock endpoints, flow test, screenshots, docs
- `df3147a` Guest: shared C core for helpers (base64, JSON, outbox spool)
- `5fc37d1` Guest agent: bridge/drain/cmd line channel for N/U events and host commands
- `6562dda` Guest: Mac notification tap (usernoted DB -> N lines)
- `c23f07d` wsm-trim: keep Notification Center when the notifications switch is on
- `cb3b27d` guest: host-seen marker so producers know whether a host listens
- `6c3cd37` guest: link routing core, OPENURL handler, route/emit-url
- `5a359a4` guest: WSM Link Router.app with build and install scripts
- `eb57e84` docs: link router, rules, browser dialog and host requirements
- `a213aee` link router: same rule matching as the Windows side
- `c36f86d` guest agent: read host commands from host-commands, add `pump`
- `fe0e4e1` notify: keep N lines within the host's limits
- `3e87e4e` window reporter: pass on the guest's N/U lines (runs `wsm-guest-agent pump`)
- `6faec9b` install-notify: install ~/bin/wsm-guest-agent for the reporter's pump
- `7a67e4c` docs: guest <-> host transport as built on both sides

</details>

### 10. Guest provisioning: unattended TCC grants, first-boot daemon, Recovery stager, guest test suite in CI

- Branch `merge/10-guest-provisioning` at `db8730ed5`, based on `merge/09-notify-links`: 2 commit(s) on top of it.
- Changes against the previous unit: 34 added, 6 modified, 0 deleted files (+2941 −18 lines).
- Shares files with earlier units: 09 (5 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/guest/run-all.sh`.
- Risks and notes: The SIP switch is held back. wsm-grants.sh still mentions `wsm-sip.sh --relax` in a comment and in one error message. scripts/wsm_fat.py keeps its OpenCore note but loses the csr-active-config tests. Adds the guest test suite to CI.
- Tests: MinGW compile proxy 66 objects and 17 binaries built, no new errors (expected MinGW-only failures: 5); doc links pass; suites: guest pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `b8a643d` guest: stable WSM Dev Signing identity for helpers
- `d393c4c` guest: wsm-grants.sh, schema-aware TCC.db grant/revoke/verify
- `83e0c89` docs: unattended TCC grants, options and host-side sequence
- `3e184d9` guest: first-boot provisioning daemon and Recovery stager
- `cec6b1c` host tools: provisioning payload builders (Python FAT image, PowerShell ISO)
- `5b16ba2` docs: unattended first-boot setup, host integration, Reims-Go comparison
- `1e7067a` docs: roadmap rows 1, 15, 19 updated for the guest automation work
- `ae5f64e` ci: run the guest test suite on Linux (pinned ShellCheck 0.11)

</details>

### 11. Shell integration: tray, global hotkeys, thumbnails, window chrome, fractional DPI, drag and drop, audio

- Branch `merge/11-shell-integration` at `d2d122f96`, based on `merge/10-guest-provisioning`: 1 commit(s) on top of it.
- Changes against the previous unit: 28 added, 11 modified, 0 deleted files (+2861 −77 lines).
- Shares files with earlier units: 09 (4 files), 06 (2 files), 02 (1 file), 04 (1 file), 07 (1 file), 08 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Tray, hotkeys, thumbnails, drag and drop and audio need a manual check on Windows.
- Tests: MinGW compile proxy 79 objects and 30 binaries built, no new errors (expected MinGW-only failures: 5); doc links pass; suites: guest pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `7026fad` Tray menu: VM state line, pause/resume, start/stop macOS, files folder, snapshots shortcut
- `bfed07f` Global hotkeys: show/hide Mac windows, quick launcher, pause/resume; settings file, API, Manager UI, tests
- `a31f692` Host resource usage: live job-object CPU cap, priority and EcoQoS on QEMU; daemon endpoint, Performance control, tests
- `9d97a2a` Taskbar/Alt+Tab thumbnails: iconic bitmaps from the last frame (opt-in), DWM thumbnail probe with screenshots, tests
- `5b82e81` Window chrome: theme-following title bar and Mica for the Manager, shell_frame helper with tests, palette screenshot
- `09f99d4` Fractional DPI: opt-in native-pixel bicubic pass for streamed Mac windows, DPI probe, setting, docs
- `c12231a` Drag and drop: IDropTarget on Mac windows with pointer position, staged drop through an optional guest dropper, tests, docs
- `a65ba7e` Audio: measured virtio-sound streams (streams=1 is output only), opt-in microphone card behind a setting, docs/audio.md, tests
- `ce217b7` Manager cards made real: Mac Files, Terminal, Developer tools (read-only), Clipboard status, Ctrl+K entries; mock scenarios, flows, screenshots
- `bb7f50b` docs/audio.md: cross-reference camera-mic.md

</details>

### 12. WinUI 3 Manager replaces the WebView2 Manager

- Branch `merge/12-winui-manager` at `026e0abf8`, based on `merge/11-shell-integration`: 2 commit(s) on top of it.
- Changes against the previous unit: 61 added, 21 modified, 6 deleted files (+7862 −2242 lines).
- Shares files with earlier units: 07 (3 files), 09 (3 files), 11 (3 files), 10 (2 files), 01 (1 file), 06 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `src/wsm-runtime/src/wsm_cli.cpp`.
- Risks and notes: User-visible switch: deletes the WebView2 Manager (src/wsm-manager) and adds the WinUI 3 Manager. Linux can only type-check the WinUI app and run its pure unit tests. The real build runs in CI (scripts/build-manager-winui.ps1).
- Tests: MinGW compile proxy 81 objects and 30 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: guest pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `e54e4af` Redesign WSM Manager UI: Windows 11 layout, runtime panel, resilient setup wizard
- `50b5b91` Manager UI v2: new pages (Desktop, Files, Developer, Snapshots, Performance), command palette, flat style kept
- `48b4fc4` WinUI 3 Manager: NavigationView shell, Mica, SettingsCard pages against wsmd
- `320ff02` WinUI Manager: setup wizard, app install, desktop, profiles, settings, palette
- `75a561d` Build and launch the WinUI Manager
- `e66f50a` WinUI Manager: notifications, links, second display, camera row
- `225b7d6` WinUI Manager: PowerToys Settings layout
- `554e0ba` WinUI Manager: Network and Snapshots pages, plain UTF-8 JSON bodies
- `b578102` WinUI Manager: collapse the banner row when closed; README layout
- `b12721b` WinUI Manager: screenshots from the live daemon
- `d69aaab` WinUI Manager: slimmer shell, no intro blurbs, Performance tiles, Desktop preview
- `157d601` WinUI Manager: graphics on Network, Snapshots, Files and Apps; cut descriptions
- `9b0858c` WinUI Manager: drop sidebar footer rows, palette button by search, remove filler descriptions
- `97a0663` WinUI Manager: screenshots of the graphics pass on Windows
- `d142822` WinUI Manager: center title and cards together in one column at any width
- `d39ab17` WinUI Manager: port the shell-integration UI from feature/all
- `5a4a3c6` WinUI Manager: more pictures, fewer sentences
- `6a66cec` WinUI Manager: memory chart shows a resting state instead of an empty box
- `ffe5494` WinUI Manager: Apps empty state as a drawn drop target, shorter error
- `1180bba` WinUI Manager: no empty Network expander, Snapshots empty state without the stray timeline
- `2417588` Launcher: WsmManager.exe starts only the WinUI Manager, no WebView2
- `7fe6064` WinUI Manager: --page, --snapshots, --screenshot; WSM root marker without the web UI
- `afc5722` Packaging: ship the WinUI Manager always, no web UI folder, accurate notices
- `95f3fc6` Remove the web Manager (src/wsm-manager) and wsmd's UI file serving
- `b24ecfa` tools/brand: keep its headless-browser helper (was tools/ui-mock/browser.mjs)
- `8ac60df` WinUI Manager: close the gaps the web Manager had over it
- `82902a6` scripts/smoke-winui.ps1: liveness and page-by-page screenshot check of the Manager
- `a227333` Docs: the Manager is WinUI 3 only
- `dfaa80a` docs/webview-removal-parity.md: every feature of the old web Manager mapped to the WinUI app

</details>

### 13. wsm.toml (Wsmfile) configuration and the Mac app library

- Branch `merge/13-wsmfile-app-library` at `1e26dea8a`, based on `merge/12-winui-manager`: 1 commit(s) on top of it.
- Changes against the previous unit: 126 added, 12 modified, 0 deleted files (+10222 −11 lines).
- Shares files with earlier units: 12 (8 files), 09 (2 files), 04 (1 file), 11 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `src/wsm-runtime/src/wsm_cli.cpp`, `tests/CMakeLists.txt`.
- Risks and notes: The largest unit by files (138). The wsm.toml schema and fixtures are checked by C++ tests that only Windows runs.
- Tests: MinGW compile proxy 85 objects and 32 binaries built, no new errors (expected MinGW-only failures: 4); doc links pass; suites: guest pass winstub pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `8730175` Wsmfile: TOML reader with positions, typed settings model and validator, sha256
- `327149f` Wsmfile: diff/apply engine with journal and rollback, export, fixtures, JSON Schema, docs
- `cf0ebbe` Wsmfile: wsmd /api/config/* on its own thread, wsm config CLI, TOML writer, Windows stub compile check
- `3db8fca` Manager: Configuration page for wsm.toml (check as you type, Diff, Apply with confirmation, Export, Import, Undo last apply)
- `4bf978c` Guest: wsm-guest-config.sh runs wsm.toml [guest] (Command Line Tools, Homebrew, formulae, defaults, launch agents, scripts), with mock tests
- `cf275ba` Guest: app library helpers (inspect dmg/pkg/zip/tar without installing, bundle metadata and update source, pkg install with sudo -n, update check/apply/rollback for Homebrew casks, App Store, Sparkle feeds and download URLs), mock tests
- `36920b6` App library: model, updater schedule, Start menu and Explorer plans, /api/library endpoints and jobs (OS-free), tests with a fake host
- `26a1c76` App library on Windows: Mac Apps Start menu reconciler, Explorer "Add to WSM" (HKCU), updater timer, /api/library on its own threads; wsmlaunch shows what a .dmg/.pkg holds before installing
- `f43a152` Manager: update badges, Updates menu (check, update all), per-app update policy and rollback, App settings (Start menu folder, Explorer, update schedule)
- `fb50991` App library: docs/app-library.md, roadmap rows for wsm.toml, the Mac Apps folder and app updates; a changed download URL is offered as an update and remembered once opened
- `e45642b` wsmfile: rename 'near' (a Windows header macro) so MSVC builds

</details>

### 14. Native storage: wsm-fs (kext + wsm-fs-pci), virtio-fs study, shares and drives mode

- Branch `merge/14-native-storage-wsm-fs` at `b79da2af3`, based on `merge/13-wsmfile-app-library`: 2 commit(s) on top of it.
- Changes against the previous unit: 68 added, 3 modified, 0 deleted files (+12229 −8 lines).
- Shares files with earlier units: 13 (2 files), 03 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `src/wsm-runtime/src/wsm_cli.cpp`, `tests/CMakeLists.txt`.
- Risks and notes: The kext and the wsm-fs-pci QEMU device need macOS and a QEMU rebuild. Held back: the virtio-fs dev-VM scripts with the owner's paths. Kept but flagged: packaging/qemu/virtio-fs-wsm/real-mac/defender-exclude.ps1, a generic Defender-exclusion helper.
- Tests: MinGW compile proxy 90 objects and 33 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass winstub pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `0058594` Native storage study: dev disk (wsm storage), sync prototype, benchmarks, docs/native-storage.md
- `748ee9b` virtio-fs (design F): Windows FUSE server + framed daemon with tests, QEMU device source (unbuilt)
- `bafea6f` docs: design F status
- `fa31537` virtio-fs-wsm: match the vhost-user-fs-pci type registration in the reims QEMU tree
- `bac34c0` virtio-fs-wsm: compiles in the reims QEMU tree (CharFrontend, core/ headers)
- `4a64775` virtio-fs works end to end on the live Mac: daemon stats, ctime follows writes, measured results in docs
- `f8faaf5` virtio-fs: in-process wsmfuse.dll mode, second live test (latency floor is the Mac client, not the host)
- `5e720b2` docs + scripts: exact steps to rebuild the virtio-fs test QEMU; AppleVirtIOFS 4 KiB limit; sync v2 (ssh transport, size+mtime, one-way .git)
- `9b93562` docs: rebuild steps for the virtio-fs test QEMU, AppleVirtIOFS 4 KiB limit
- `c91cfa4` docs: NFS client test (design H): 80 MB/s, 152k warm stat/s with an old server
- `5cd8a56` Native FS kext experiment 1: WsmFs loads and mounts on macOS 26 (SIP on); dev VM scripts; probe device/kext sources
- `0e353c7` Native FS client kext + wsm-fs-pci device: first end-to-end results (243 MB/s cold read, probe round trip 0.2 us polling / 34 us MSI)
- `abaec56` wsm-fs: host metadata cache + watcher, handle cache, async close, per-opcode stats; kext polling defaults; results
- `bcd611a` wsm-fs: invalidation ring (host watcher -> guest), DLL poll API, device pump
- `7ded3ba` real-Mac install/uninstall scripts for wsmfs (reversible), guest mount daemon
- `d5d67e9` wsm-fs host: symlinks (marker files), open-handle size fix for listings
- `3709cb2` wsm-fs host: POSIX rename over open files, persisted file modes (exec bits), no echo of own changes on the ring
- `dfa0023` wsm-fs client: symlinks, noxattr default, invalidation ring consumer, interrupt-filter wake path, README
- `95bf673` wsm-fs host: fix lock-order deadlock between closer thread and requests
- `b810943` wsm-fs host: 3 s own-change suppression window (AV scans touch files late)
- `cf9e477` wsm-fs: stale host handle fix after rename-over, client releases pagein handle; git works on the mount
- `9a31209` wsmfs on the real Mac: install scripts fixed, mount owner uid/gid, Defender exclusion script, final results
- `0a5d74d` wsm-fs: drives mode (all fixed drives as folders, system folders read-only), real Mac switched to root=*
- `5680ee5` wsm-fs host: named shares from a live-reloaded config file (generalizes drives mode), safe watcher shutdown
- `76881dc` wsm-fs client README: write the NUL separators as \0, not raw NUL bytes
- `1292ff0` wsm-fs: WRITE checks read-only on the file it writes (every write failed in drives mode)
- `3a8ef48` wsm-fs: reject guest lengths that wrap (header len under 40, RENAME name without NUL)
- `5477f8d` wsm-fs: an unreadable share config keeps the current shares instead of exporting every drive
- `97b05e6` wsm-fs: follow junctions before writing to a protected folder; refuse names Win32 would rewrite
- `773a07b` Fix merge: restore job_command closing brace

</details>

### 15. Guest bundle (wsmg), Mac running-apps mirroring, WSM Companion, clipboard, drag-out, download progress

- Branch `merge/15-guest-bundle-companion` at `d1b555c93`, based on `merge/14-native-storage-wsm-fs`: 2 commit(s) on top of it.
- Changes against the previous unit: 66 added, 35 modified, 0 deleted files (+12596 −129 lines).
- Shares files with earlier units: 09 (10 files), 13 (7 files), 11 (7 files), 12 (4 files), 10 (2 files), 14 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `docs/windows-integration-roadmap.md`, `src/wsm-runtime/src/wsm_cli.cpp`, `src/wsm-runtime/src/wsmd.cpp`, `tests/CMakeLists.txt`, `tests/guest/run-all.sh`.
- Risks and notes: Large guest-side unit (wsmg, Companion, clipboard, drag-out). wsmd.cpp and wsm_cli.cpp are hub files whose versions here were produced by the split's fuzzy merge: review them.
- Tests: MinGW compile proxy 104 objects and 41 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `170ea00` Guest: wsmg multi-call tool, deterministic bundle builder, Linux tests (WIP: apps/companion pending)
- `54dc748` Guest: running-apps mirroring (wsm_apps, A/M/L lines, ACTIVATE/QUIT/HIDE/APPS_SYNC/W in pump), reporter passes A/M/L
- `0cec500` Host: Mac running-apps model (A/M parse, merge with Windows windows, tray section, taskbar entries, /api/mac/* handler) + tests
- `6b9fd98` Host companion model: W document, path mapping and L launch allowlist
- `4d5a54c` WSM Companion.app: menu-bar app for the Windows host's apps, windows and folders
- `10ef688` Companion: Hub (change-only W, rate-limited L log) and /api/companion endpoints; docs/companion.md
- `572cda3` Host guest payload updater: guest_bundle.{hpp,cpp} with tests
- `c5dac98` Guest bundle: prebuilt app bundles survive packing; determinism test
- `64edbcc` Docs: guest bundle (layout, install, update endpoints, migration table), Mac apps mirroring, protocol and roadmap
- `9406809` guest_bundle: AsyncUpdater runs checks and installs off the HTTP thread
- `3710c5d` guest_integration: one queue for Mac apps, companion and APPS_SYNC sends
- `c2960aa` tray: Running on the Mac section with activate, hide and quit
- `aafb954` companion_host: Windows snapshot builder and L actions
- `004bb45` wsmd: wire the guest updater, Mac apps model and companion hub
- `c9f63b5` release: build the guest payload into <stage>\guest
- `27f1734` Docs: guest updater, Mac apps and companion are wired into wsmd
- `f6cbb64` Fix single-backslash path literals
- `556ec08` wsm mac-app: list, activate, hide, quit and sync the Mac's running apps
- `3c5e5e4` Mac apps taskbar button with a jump list for windowless Mac apps
- `a79b887` companion: Store apps in the Windows snapshot
- `986cb4f` Host calls run ~/bin/wsmg when the guest payload is installed
- `13b8b41` Roadmap: taskbar button, mac-app verbs, Store apps and wsmg host calls written
- `da14738` Dock badges on Mac apps' taskbar buttons
- `f61150e` Manager: Running on the Mac page, companion log, guest tools row
- `620381c` Guest: clipboard images and rich text (B offers, CLIP documents)
- `f6883fd` Host: clipboard images and rich text both ways
- `4b01028` Guest: report file drags (D offers) from wsm_apps watch
- `da38117` Host: drag files out of Mac windows onto Windows
- `f41ef54` Guest: declare gSupport before the clipboard code uses it; Objective-C syntax check on Linux
- `3b5038e` Guest: download progress as P lines (NSProgress on ~/Downloads and ~/Desktop)
- `bf68d85` Host: Mac download progress on the taskbar buttons
- `43f9ceb` WinUI Manager: Running on the Mac page and the WSM tools in macOS row
- `c3855f9` Type-check the WinUI Manager and unit-test MacApps off Windows
- `17d5afa` Companion: also refuse file types that run on open (.pyz, .pyc, .ahk, .wsb, .iqy, ...)

</details>

### 16. The Mac's command line, AI agents and the MCP server

- Branch `merge/16-mac-shell-agents` at `0c2d054cd`, based on `merge/15-guest-bundle-companion`: 2 commit(s) on top of it.
- Changes against the previous unit: 15 added, 23 modified, 0 deleted files (+5067 −22 lines).
- Shares files with earlier units: 15 (18 files), 12 (3 files), 10 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `src/wsm-runtime/src/wsm_cli.cpp`, `tests/CMakeLists.txt`, `tests/guest/run-all.sh`.
- Risks and notes: MCP server and AI-agent support. wsm_cli.cpp and wsmd.cpp come from the fuzzy merge: review them.
- Tests: MinGW compile proxy 108 objects and 44 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `f3b595f` Host: mac_shell model for wsm shell/exec/path
- `970e714` Host: agent switches and activity log
- `2dec601` Host: MCP server model for wsm mcp
- `e0b75b4` Guest: wsmg ui for agents (tree, click, type, key, screenshot)
- `8f40378` wsm.exe: macOS shell, exec, path, power verbs, terminal profile, mcp, ui
- `abbef0b` wsmd: agent switches, activity log and Terminal profile API
- `c5cc407` Manager (web): command line and AI agents on the Developer page
- `59745ff` WinUI Manager: AI agents on the Developer page
- `3146b25` Docs: the Mac's command line (mac-shell.md) and AI agents (agents.md)

</details>

### 17. WSM menu on the Mac: wsmg settings, toggle menu, session menu and /api/guest/settings

- Branch `merge/17-wsmg-settings-menu` at `cf9198ead`, based on `merge/16-mac-shell-agents`: 2 commit(s) on top of it.
- Changes against the previous unit: 7 added, 29 modified, 0 deleted files (+1782 −39 lines).
- Shares files with earlier units: 15 (10 files), 16 (9 files), 12 (3 files), 13 (3 files), 06 (3 files), 08 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: wsmd.cpp comes from the fuzzy merge (95f3fc6): review it. The /api/guest/settings route is new API surface.
- Tests: MinGW compile proxy 109 objects and 45 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `01b64ed` wsmg: the app library, wsm.toml [guest] and wsmfs under wsmg
- `a951920` wsmg: settings, a toggle menu and the full-session account's menu
- `e6cf8bc` test_guest_bundle: copy the wsmfs sources into the CRLF checkout too
- `bbf5bd6` Full session: stop when the Mac session's menu asks to go back
- `33ad0f6` WSM Companion: Settings submenu and the full-session menu
- `6348956` Docs: the WSM menu on the Mac (wsmg settings, menu, session-menu)
- `ba60e09` wsmd: /api/guest/settings, the Mac's switches from Windows
- `cf7c407` Manager: Mac > Settings page
- `562f9d6` Docs: the Manager's Mac settings page and /api/guest/settings

</details>

### 18. WSM bus: wire contract, QEMU wsm-bus-pci, WsmBus.kext and host library

- Branch `merge/18-wsm-bus` at `42f99ecb4`, based on `merge/17-wsmg-settings-menu`: 2 commit(s) on top of it.
- Changes against the previous unit: 34 added, 2 modified, 0 deleted files (+5217 −0 lines).
- Shares files with earlier units: 14 (1 file), 17 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: The QEMU wsm-bus-pci device and WsmBus.kext need a QEMU rebuild and macOS. The bus host library runs its Linux suite.
- Tests: MinGW compile proxy 110 objects and 46 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `b4bbb3d` WSM bus: wire contract, C ring + guest control core, host C++ library, loopback tests
- `3802122` WSM bus: QEMU device wsm-bus-pci, WsmBus.kext (PCI driver, user client, HID nubs), libwsmbus, wsmbusctl
- `7b1144d` WSM bus: docs/wsm-bus.md and the Linux test runner tests/bus/run.sh
- `3cbca26` Bus kext: start the core via runAction (closeGate is protected); libwsmbus: MACH_PORT_NULL
- `235aa11` Bus: hold the CLOSE_ACK until a process lets go of a channel the host closed
- `33ab921` WsmBus.kext: build stub for the SDK-missing IOHIDPrivateKeys.h (builds on macOS 26.5 SDK)

</details>

### 19. Virtual devices over the WSM bus: audio, camera, input, dedicated USB, Wi-Fi status, Devices page

- Branch `merge/19-virtual-devices` at `27b585acf`, based on `merge/18-wsm-bus`: 2 commit(s) on top of it.
- Changes against the previous unit: 58 added, 27 modified, 0 deleted files (+10782 −32 lines).
- Shares files with earlier units: 18 (7 files), 13 (7 files), 17 (3 files), 11 (2 files), 12 (2 files), 16 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Gets runtime_host.cpp resolved by hand: c290f99's version without the second-display lines of 3773e26 (unit 26), on which f0606ed was written. device_host.cpp checked by the compile run. 36ef144, which fixes code that unit 22 adds, moved to unit 22.
- Tests: MinGW compile proxy 121 objects and 52 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `c29913f` Camera and microphone: feasibility study, USB video devices in the passthrough list, wsm usb list/attach/detach
- `272cf7f` Audio: resampler, drift controller, FIFO and both bus bridges (pure, tested)
- `47fca56` Audio: WASAPI render/capture runners for the bus bridges (Windows)
- `c3aa5c8` WSM Audio: real-time IO core of the Mac HAL plug-in (C) + tests against the host bridges
- `6fc455a` WSM Audio: the macOS HAL plug-in (AudioServerPlugIn), bundle, build/install scripts, SDK check
- `0208087` Camera: frame formats, JPEG check, format choice, fragmenter (host) + reassembler (Mac, C), tests
- `70afcc2` Camera: Media Foundation capture runner for the CAMERA bus channel (Windows)
- `ed248ff` Camera: CMIO camera extension + activator app (Mac), packaging and build script
- `72f13d7` Camera (UVC route): USB Video Class core and frame mailbox for a QEMU wsm-uvc camera, tests
- `6a93d71` Camera (UVC route): QEMU wsm-uvc USB device glue and add-to-tree script
- `bafb69e` Camera (UVC route): host feeder - format offer, MSVC-safe mailbox writer, MF capture
- `9fa3dff` Input: HID descriptor validation, synthesized keyboard/mouse/gamepad, Windows input translation, sharing policy
- `7bc2bc4` Input: Raw Input / XInput host (Windows) behind a HID sink interface
- `dc9633d` USB: dedicated-device manager - state machine, guard rails, remembered choices, JSON API
- `7799401` USB: wire the dedicated-device manager into wsmd and the CLI
- `17b9ff7` Wi-Fi (cosmetic): host status JSON for the STATUS channel and a read-only Wi-Fi reader
- `1b1b410` Devices: settings model (devices.json / API / Wsmfile) and safe QEMU arguments
- `f0606ed` Devices: DeviceHost (Windows) and the wsmd wiring
- `726134d` Wsmfile: [devices] section (audio, camera, input rules, Wi-Fi status, USB choices)
- `a694e12` Manager: Devices page for the virtual devices, and GET /api/devices/endpoints
- `c4daef5` Docs: virtual-devices.md, roadmap and audio.md updates; per-channel audio stats in the device status
- `c290f99` Fix Windows paths written with single backslashes in string literals
- `66696cc` device_settings: args_match compares each argument (reims-ctl stores them separately); keeps wsm-fs-pci in vm.toml

</details>

### 20. Window placement: Accessibility placement, Snap and Maximize, owned windows, per-window positions

- Branch `merge/20-window-placement` at `59d53c31d`, based on `merge/19-virtual-devices`: 2 commit(s) on top of it.
- Changes against the previous unit: 7 added, 17 modified, 0 deleted files (+1237 −91 lines).
- Shares files with earlier units: 01 (5 files), 15 (4 files), 02 (3 files), 16 (2 files), 19 (2 files), 17 (1 file).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`, `tests/guest/run-all.sh`.
- Risks and notes: Accessibility placement runs in the guest (macOS): not testable here.
- Tests: MinGW compile proxy 123 objects and 54 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `6214680` wsm_winshot: PLACE sets a window's frame through Accessibility
- `6002cfc` Windows Snap and Maximize resize the Mac window through Accessibility
- `070e44a` Compositor: a snapped window keeps its tile like a maximized one
- `7c31ba6` Streamer: sheets, dialogs and panels belong to their window
- `54cf3f1` Compositor: owned windows for parent_window_id
- `c0c9730` Docs: Accessibility placement, kept Snap tiles and owned windows
- `1b1af75` Windows maximize fills the work area; top-edge resizing; exact drag ends
- `009c1f2` Owned windows: late parents and modal flash
- `4a0a388` Title-bar double-click maximizes; top-edge presses start the size loop
- `40565ca` Streamer: each window keeps its own place on Windows
- `22af3bf` The Mac screen grows to the largest monitor in window mode
- `bdb0094` Docs: work-area maximize, title-bar double-click, top edge, modal flash, per-window positions, the Mac screen and the monitor

</details>

### 21. Documentation set and README rewrite; updater follows fav-devs/WSM releases

- Branch `merge/21-docs-and-updater` at `08d64bd18`, based on `merge/20-window-placement`: 2 commit(s) on top of it.
- Changes against the previous unit: 8 added, 21 modified, 0 deleted files (+1176 −208 lines).
- Shares files with earlier units: 12 (4 files), 15 (3 files), 17 (2 files), 05 (1 file), 19 (1 file), 11 (1 file).
- Risks and notes: README and the documentation set are rewritten. The updater now follows fav-devs/WSM releases. The README screenshots point to assets/screenshots/s1.png and s2.png, because docs/media is held back.
- Tests: MinGW compile proxy 123 objects and 54 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `b1006b7` Docs: rewrite the README and add a full documentation set
- `5469528` Updater follows fav-devs/WSM releases (not upstream); Format-DataDrive.ps1 safe NTFS formatter for the spare SSD

</details>

### 22. Adaptive memory: balloon, wsm-memd, policy engine, Memory page

- Branch `merge/22-adaptive-memory` at `2ca168ff2`, based on `merge/21-docs-and-updater`: 2 commit(s) on top of it.
- Changes against the previous unit: 27 added, 61 modified, 0 deleted files (+9129 −93 lines).
- Shares files with earlier units: 19 (19 files), 17 (13 files), 18 (12 files), 10 (7 files), 20 (4 files), 21 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Gets 36ef144 from unit 19. runtime_host.cpp is resolved by hand: d60f1ff's version without the second-display lines. Fix-up: keeps a wsmfile test fixture that d187d95 deletes on feature/all only as a side effect of the canvas branch.
- Tests: MinGW compile proxy 127 objects and 58 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `3326a2c` Adaptive memory: policy engine (used + headroom) with simulated-Mac tests
- `0bcd9a3` Adaptive memory: balloon in wsm-bus-pci (QEMU) and WsmBus.kext
- `dd0a835` Adaptive memory: wsm-memd daemon and wsmg memory
- `c3aff2e` Adaptive memory: wsmd reads the Mac's report and writes the PC's side
- `cd0427e` Adaptive memory: whp_memprobe, the Windows de-risk test
- `7b67483` docs: adaptive memory design, roadmap #35, bus and wsmg references
- `17bf7f3` wsm-bus-pci: balloon off by default; trim modes for section-backed RAM
- `3102b09` Adaptive memory host half: release setting, vm.toml flag, release check, wsm memory
- `24a62e1` whp_memprobe v2: section-backed RAM, two views, hang watchdog, PC memory lists
- `347dd46` docs: adaptive memory on section-backed RAM (why discard hung, trim, release check)
- `ed0ef6b` wsmg memory status: say when Windows keeps the pages (release off)
- `af8159d` wsm-memd: no flapping at idle; status names the real balloon mode
- `d3309be` wsmd: tell the guest the balloon mode; wsm memory verify on clones
- `b0a9119` docs: adaptive memory measured on the clone; cooldown and status fixes
- `3b00e2e` wsmd: keep trying to open the WSM bus, and say why it is not open
- `0ba74b7` wsm-memd: release in proportion; short wait after a clean hog, long after pressure
- `9e08629` docs: real-Mac adaptive memory numbers, proportional release, bus retry
- `d3dadc6` wsm-memd: give everything back when pressure stays critical or macOS stalls
- `2d7fd3b` wsmg: memory setup/doctor; adaptive memory on by default from first boot
- `d60f1ff` wsmd: WSM's own QMP socket; find reims-ctl's; bus watcher no longer waits for QMP
- `8c8d5c1` Adaptive memory on by default: release=auto, a release guard, the kext in the payload, [memory] in wsm.toml
- `80736fe` Manager: Memory page (adaptive memory)
- `7ea9246` docs: adaptive memory on by default, setup, self-protection, the Memory page
- `a581813` Adaptive memory: follow what macOS actually uses, free-page hints, resilient report
- `e5ed7c9` Adaptive memory: Windows trims QEMU toward the last use when the Mac stops reporting
- `d187d95` wsmd: remember the balloon= QEMU was started with across a wsmd restart
- `36ef144` Devices: fix the bus-started file path (single backslashes made it \r...\b)

</details>

### 23. Mac Mode: independent-flip / exclusive-fullscreen desktop present path

- Branch `merge/23-mac-mode-presenter` at `ac7f9c276`, based on `merge/22-adaptive-memory`: 2 commit(s) on top of it.
- Changes against the previous unit: 1 added, 11 modified, 0 deleted files (+431 −9 lines).
- Shares files with earlier units: 02 (5 files), 22 (4 files), 21 (1 file), 20 (1 file).
- Risks and notes: Independent-flip and exclusive-fullscreen presentation need real GPUs and monitors. The Defender script is held back; docs/mac-mode.md says so. Placed before the wsmd API unit (25), whose commits were written on top of this one.
- Tests: MinGW compile proxy 127 objects and 58 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `25d9bf1` Mac Mode: opt-in reversible Defender config; DWM findings and design
- `1e48684` Mac Mode: independent-flip / exclusive-fullscreen desktop present path
- `1db44a2` docs/mac-mode.md: independent-flip presenter is implemented; launcher API

</details>

### 24. Window mode: resize grips, LZ4 frames, window pictures over the WSM bus, ScreenCaptureKit streaming

- Branch `merge/24-window-mode` at `79d231f98`, based on `merge/23-mac-mode-presenter`: 2 commit(s) on top of it.
- Changes against the previous unit: 14 added, 30 modified, 0 deleted files (+3950 −279 lines).
- Shares files with earlier units: 22 (10 files), 20 (7 files), 23 (4 files), 19 (3 files), 01 (3 files), 18 (2 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: LZ4 frames and window pictures over the bus need a VM. runtime_host.cpp is resolved by hand: f440b0d's version without the second-display lines. 7e50a88, which ports this unit's routes into unit 25's threaded handler, moved to unit 25.
- Tests: MinGW compile proxy 129 objects and 60 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub pass winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `93af0e1` Window mode: resize grips, bounded size negotiation, guest display setting, LZ4 frames (pure logic + tests)
- `50bb3df` Window mode: sizing cursors, wider grips, instant resize preview, one size decision
- `5d0f450` Window mode: per-stage stats, LZ4 frames, live AX resize, Mac display setting
- `75f74e2` Docs: window mode resizing, speed, Mac display resolution, size feedback loop; Settings card
- `3f33ae2` Window pictures over the WSM bus: new class WINDOW (7), no ssh tunnel
- `7e41f67` winshot: event-driven SCStream capture backend (auto), idle throttle, wake pipe; hide SCK indicator chips
- `f297e67` winshot: cover the ScreenCaptureKit sharing chip in streamed frames with a pre-stream reference
- `9446613` winshot: stream at window size plus headroom, crop on read (resize needs no reconfiguration); unthrottled frame interval
- `3a0d850` docs: feasibility of exporting Mac window textures from the vGPU
- `bb37472` docs: measured WindowServer/fps cost of SCK window streaming vs framebuffer path

</details>

### 25. wsmd lifecycle and API: WinUI Manager owns WSM, access token, event stream, single instance

- Branch `merge/25-wsmd-api-lifecycle` at `de65d6398`, based on `merge/24-window-mode`: 2 commit(s) on top of it.
- Changes against the previous unit: 10 added, 57 modified, 0 deleted files (+4471 −1549 lines).
- Shares files with earlier units: 12 (20 files), 22 (9 files), 13 (6 files), 24 (5 files), 15 (4 files), 17 (3 files).
- Files shared with other units whose version here came from the fuzzy fallback merge (review these): `tests/CMakeLists.txt`.
- Risks and notes: Security-relevant: adds the API access token and single-instance behaviour. Many Manager pages change. Comes after units 23 and 24, because its commits (715eeb4, 7164998) were written on top of theirs. Gets 7e50a88 from unit 24. runtime_host.cpp is resolved by hand: 8055ea8's version without the second-display lines.
- Tests: MinGW compile proxy 129 objects and 60 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `a806adb` WinUI Manager owns WSM: one lifecycle model, auto-start wsmd, Mac state chip
- `715eeb4` Slow is not down: busy state, resilient setting writes, wsmd API that keeps answering
- `927a171` wsmd API: per-user access token and a pushed event stream
- `3c71e66` Manager: Wsm.NoService is Wsm.Waiting after the lifecycle merge
- `c5e4f98` wsmd: keep user/installer extra args (wsm-fs-pci, own -qmp) when regenerating vm.toml extra_args
- `8055ea8` wsmd: fix runtime_host extra-args rewrite (escapes), build wsmlaunch with core headers
- `7164998` wsmd: single-instance mutex (Local\WSM.wsmd.<hash>); launchers check it before spawning
- `8cb1a0b` wsm launch <bundle_id>: implement (POST /api/apps/launch with the token)
- `eadc539` wsmd: url_decode only decodes a real %XX (a bad escape crashed the daemon)
- `7e50a88` wsmd: add window-stats and guest-display routes to the threaded handler

</details>

### 26. Canvas display (window mode, step B), traffic lights and real multi-display Desktop mode

- Branch `merge/26-canvas-multi-display` at `b385d308d`, based on `merge/25-wsmd-api-lifecycle`: 2 commit(s) on top of it.
- Changes against the previous unit: 22 added, 49 modified, 0 deleted files (+6923 −372 lines).
- Shares files with earlier units: 24 (14 files), 25 (11 files), 22 (7 files), 20 (5 files), 23 (2 files), 09 (2 files).
- Risks and notes: Large (72 files). wsm_winshot.m is resolved by hand: c826d5e's version with 036dec6's rename of main back (wsm-agent arrives in unit 29); Objective-C is not compiled here. c826d5e's edit to wsm_agent_main.m ships with unit 29, which creates that file.
- Tests: MinGW compile proxy 135 objects and 64 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `d27068a` docs: Step B canvas display, live probe results and design
- `840dc36` Canvas display (step B): controller, frame sources, streamer integration
- `35daf1c` Canvas display: settings API, wsm.toml [windows] canvas, VM argument, Manager switch, docs
- `48fcf88` wsm_winshot: refresh the chip patch while the pointer is over the traffic lights; per-stage frame timing in debug output
- `1fbb797` wsm_winshot: hwprobe and scprobe developer commands (time SkyLight and one-shot ScreenCaptureKit window capture)
- `c864838` Resize drag: guard that always releases the Mac's button (window gone, button up, timeout, focus loss, stop); docs and measurements of the live edge drag
- `ea3ffdc` Canvas display on by default (auto); firstboot turns Spotlight indexing off
- `bcaa89b` Window mode: traffic lights via Accessibility (step 1)
- `e84e5e5` Fix stale PROTO 2 expectation in the winshot client test; commit the window-mode path note and the canvas comment
- `3773e26` Second Mac display: settings, QEMU args at VM start, pure logic with tests, plan and test plan
- `c826d5e` Window mode cleanup (step 4): drop the second-display feature and the legacy capture switches
- `a737efb` Canvas: send a slotless window off the canvas display; record the resize and transport measurements (steps 5, 6)
- `5a1b20c` Multi-display: restore second_display.hpp for heads 2 and 3 (N monitors), VNC :17/:18 and the per-head resolution list at VM start
- `1572616` Multi-display settings: [vm.display.extra] in wsm.toml (model, plan, export, schema, fixtures), wsm display CLI, main_monitor defaults to 0
- `eaddb1c` Desktop mode with real extra Mac displays: one window per Windows monitor, heads 2/3 plugged on open, per-head pointer routing, ARRANGE
- `5ea9a9c` Manager Devices card and mock-wsmd route for the extra Mac displays (/api/settings/second-display)
- `ef35f63` Multi-display: head 0 on the primary monitor by default, docs/multi-display.md, canvas_index finds head 1 by id (main + 1)
- `5f8dddd` multi-display.md: state what was and was not verified live
- `3531265` Window mode: keep Mac windows up for 30 s while the window reporter reconnects (no more close/reopen on every hiccup)
- `e427bb6` Multi-display: unplug the extra heads when Desktop mode fails before opening their windows
- `0e33041` Canvas never falls back to a multi-display head; keep a user's own -vnc; atomic frame counter

</details>

### 27. Host governor and idle pause / idle shutdown

- Branch `merge/27-host-resources-idle` at `b9a4fb1c4`, based on `merge/26-canvas-multi-display`: 1 commit(s) on top of it.
- Changes against the previous unit: 0 added, 9 modified, 0 deleted files (+164 −31 lines).
- Shares files with earlier units: 26 (3 files), 11 (2 files), 22 (1 file), 12 (1 file), 25 (1 file).
- Risks and notes: Idle pause and shutdown need a running VM and user-idle detection. 8b3ee7e (keep the Mac awake under wsm exec) moved to unit 28: it uses that unit's wake proxy.
- Tests: MinGW compile proxy 135 objects and 64 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `c91e117` Docs: plan freeze and wake for an idle Mac VM
- `e9322e8` Host governor: background = 90 s without Mac input, not quiet CPU; Balanced background cap 30%
- `c978687` Balanced never hard-caps (it stalls the guest); window reporter backs off on a static desktop
- `fd5afa8` Idle pause with Mac windows open: 10 min without real input, none focused, QEMU under 1 core; wakes on input or focus
- `7189af0` Make the idle shutdown time configurable (minutes), with a Manager setting
- `e3ccd62` Idle pause: quiet means under 80% of the vCPUs, not under 1 core (qemu alone costs 1-1.8 cores)
- `846fbcd` Idle pause: don't freeze the Mac while a windowless build or dev server is running
- `6d3e514` Idle shutdown: never shut down a Mac that was paused with windows open
- `160f6e2` Idle shutdown setting: "on" keeps the minutes, "minutes" never turns it on
- `3671d67` Idle pause: keep the Mac windows while frozen; downloads, audio and dev servers count as work (also: a folder per dropped file)

</details>

### 28. Loopback tunnels and wake on connect (Tailscale wake gateway)

- Branch `merge/28-loopback-wake` at `e901db0ed`, based on `merge/27-host-resources-idle`: 2 commit(s) on top of it.
- Changes against the previous unit: 5 added, 15 modified, 0 deleted files (+1214 −14 lines).
- Shares files with earlier units: 25 (3 files), 07 (3 files), 12 (2 files), 24 (2 files), 27 (2 files), 22 (1 file).
- Risks and notes: Wake on connect through a Tailscale wake gateway needs a tailnet. Comes after unit 27, because its commits were written on top of it. Gets 8b3ee7e from unit 27.
- Tests: MinGW compile proxy 135 objects and 64 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `db7102b` Auto-forward the Mac's loopback listeners to the PC; wsm net replay for blocked ports
- `55da4d2` Loopback tunnels: the Mac pushes listener changes (wsm_netwatch) instead of the daemon polling lsof
- `c7890e2` Loopback: run the watcher as 'wsmg netwatch', push tunnel changes on /api/events, add wsm-mac-guest skill
- `46a8420` Loopback tunnels: never open one for a port this PC already listens on (any address)
- `4b407c3` Auto-forward the Mac's wildcard listeners too (not macOS's own services)
- `6d06dbb` Wake on connect: a loopback proxy resumes or starts the Mac and opens its app when a remote client connects
- `de3f506` Wake gateway: ask before a tailnet caller wakes the Mac
- `a2c748a` Manager: approve or deny wake requests on the Network page
- `f327c15` Manager: show wake requests near the top of the Network page
- `7cb6d70` Wake gateway: don't treat a caller without a Tailscale login as this PC
- `ecad5b5` Wake gateway: read the request before closing so the reply isn't reset
- `2e1058d` Wake gateway: read caller identity from the header block only; never let a remote name be "local"
- `c3dca47` Loopback tunnels: one netwatch watcher at a time
- `8b3ee7e` Keep the Mac awake under wsm exec/shell; hold adaptive memory off while it builds

</details>

### 29. Guest: one signed wsm-agent executable for every TCC-holding module

- Branch `merge/29-wsm-agent-binary` at `53bf98e6d`, based on `merge/28-loopback-wake`: 2 commit(s) on top of it.
- Changes against the previous unit: 1 added, 29 modified, 0 deleted files (+544 −217 lines).
- Shares files with earlier units: 28 (5 files), 24 (4 files), 16 (4 files), 09 (3 files), 22 (3 files), 10 (2 files).
- Risks and notes: Fix-ups: makes wsmg and build-all.sh pass shellcheck, which CI's guest job runs. On feature/all, 036dec6 breaks that check.
- Tests: MinGW compile proxy 135 objects and 64 binaries built, no new errors (expected MinGW-only failures: 6); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `036dec6` Guest: one signed executable, wsm-agent, with every TCC-holding module as a mode
- `dea0239` wsmg tests: isolate every system path (fs status, session menu), physical tmp dir on macOS, BSD stat; wsmg: overridable mount_wsmfs helper and boot plist dir; LF for extensionless scripts

</details>

### 30. Bluetooth as a shared virtual controller

- Branch `merge/30-bluetooth` at `876ef3ba2`, based on `merge/29-wsm-agent-binary`: 1 commit(s) on top of it.
- Changes against the previous unit: 16 added, 11 modified, 0 deleted files (+4930 −63 lines).
- Shares files with earlier units: 24 (4 files), 26 (4 files), 19 (1 file), 09 (1 file), 22 (1 file).
- Risks and notes: bt_winrt.cpp uses C++/WinRT headers, which MinGW lacks: only MSVC compiles it. Real controllers need hardware.
- Tests: MinGW compile proxy 137 objects and 65 binaries built, no new errors (expected MinGW-only failures: 7); doc links pass; suites: guest pass hostmodel pass bus pass memory pass winstub fail(rc=1) winui pass installer pass.

<details><summary>Source commits (feature/all)</summary>

- `1e04654` Disable bluetoothd in the guest trim (no controller in the VM)
- `4dd38c1` bluetooth: wsm-bt QEMU USB dongle and the HCI link to wsmd
- `7c09c98` bluetooth: HCI controller emulator, stage 1 (a controller macOS can bring up)
- `8de40e1` bluetooth: wsmd side - settings, link thread, DeviceHost wiring
- `0559b4f` bluetooth: stage 2 - LE scan results from Windows reach the Mac
- `207460c` bluetooth: stage 3 - connect and GATT through Windows
- `1710862` docs: Bluetooth as a shared virtual controller

</details>

## Left out of the units (for the owner to decide)

Nothing below is in any `merge/*` branch. All of it is still on `feature/all`.

| What | Paths | Why left out |
|---|---|---|
| SIP relax feature (commit `9eb6020`) | `src/wsm-guest-agent/grants/wsm-sip.sh`, `scripts/wsm-oc-csr.py`, `tests/guest/test-sip.sh`; the `wsmg sip` dispatch line, its bundle entry and the csr-active-config part of `tests/guest/test_fat_csr.py` (removed as fix-ups) | Asked to be kept out. It changes the guest's System Integrity Protection through OpenCore. `docs/unattended-grants.md` carries a "held back" note. |
| Logo design explorations | `tools/brand/bold/*`, `tools/brand/clean/*`, `tools/brand/flat/*`, `tools/brand/variants/*`, `tools/brand/candidate-*.svg`, `tools/brand/candidates.html` (42 files) | Design explorations; the chosen logo and the icon builder are in unit 04. |
| Research and historical write-ups | `docs/window-texture-export-feasibility.md` (feasibility research), `docs/ui-redesign-test-report.md` (one-off test report) | Design explorations, not product documentation. Links to them were unlinked. `docs/window-mode-path.md` stays, because source comments cite it. |
| Large media | the 272 files `feature/all` adds under `docs/media/` (19.9 MiB of screenshots and videos); the 6 files already on `main` there are unchanged | Large binaries. The README's Screenshots section points to `assets/screenshots/s1.png`, `s2.png` and `assets/videos/*`, which are already on `main`; images whose target was held back were removed. |
| Logs with personal paths | `docs/amd-gpu-qemu-log-excerpt.txt`, `docs/amd-nightly-test-qemu.log` | QEMU logs with the owner's user name, home directory and machine paths. |
| Dev scripts with personal paths | `packaging/qemu/virtio-fs-wsm/devvm.ps1`, `launch-test-vm.ps1`, `launch-test-vm-inprocess.ps1`, `devsession.sh` (runs `devvm.ps1`), `packaging/patches/e887a6a/clone-test-launch.sh.txt` | Hard-coded paths under the owner's home directory and machine. |
| Machine-specific disk tool | `scripts/Format-DataDrive.ps1` | Formats one specific spare SSD of the owner's by model. |
| Defender script | `scripts/Set-MacModeDefender.ps1` | Asked to be kept out. `docs/mac-mode.md` names it as held back. |

Held-back commits, which are in no unit:

| Commit | Subject |
|---|---|
| `81c9972` | Eight WSM logo variants with comparison sheet |
| `9f90e2a` | Eight flat logo variants (square meets circle) |
| `bf72127` | Six clean glyph-on-tile logo variants |
| `649cd90` | Eight bold logo directions |
| `9eb6020` | guest: relax/restore SIP for one boot via OpenCore csr-active-config |

The four logo commits add only exploration files. Of `9eb6020` (the SIP switch), the parts that are not SIP-specific
went to unit 10: `scripts/wsm_fat.py`, the FAT half of `tests/guest/test_fat_csr.py`, and its line in
`tests/guest/run-all.sh`.

### Redactions (inside files that are in the units)

- The owner's Windows account name appeared in about 20 paths in docs, scripts and tests. It is replaced by `you`,
  e.g. `C:\Users\you\...`.
- The owner's Tailscale address in `tools/mock-wsmd/server.mjs` is replaced by a documentation address in the CGNAT
  range, `100.64.0.7`.
- Generic example names (`DESKTOP-WSM`, `/Users/wsm`, `C:\Users\me`) are kept.

### Also for the owner to look at

- `packaging/qemu/virtio-fs-wsm/real-mac/defender-exclude.ps1` (unit 14) is a second, generic Defender-exclusion script.
  It is kept because it has no personal paths, but it is the same kind of tool as the held-back one.
- `tools/brand/build.mjs` keeps a `candidates` mode that reads the held-back `tools/brand/candidates.html`.
- Remaining mentions of the held-back SIP switch, which are text only and change no behaviour:
  - `src/wsm-guest-agent/grants/wsm-grants.sh`: header comment and one error message;
  - `scripts/wsm_fat.py`: module docstring;
  - `tests/guest/mock/plutil`: docstring;
  - `tests/guest/run-all.sh`: a step label;
  - `docs/windows-integration-roadmap.md`: row 19.
- Pre-existing on `feature/all`, not fixed here:
  - `tests/winstub/check.sh` fails from unit 25 on. `wsmfile_service.cpp` needs `read_token`, which `api_auth.hpp`
    declares only under `_WIN32`. `wsm_app_launcher.cpp` needs `CreateMutexW`/`OpenMutexW`, which are missing from the
    stub headers. CI does not run this check.
- Not tested anywhere here:
  - macOS code: Objective-C, kexts, the guest shell scripts on a real Mac;
  - the QEMU patches, which need a QEMU rebuild;
  - anything that needs a running VM, a GPU, Bluetooth or a network bridge.

## Split fix-ups (changes that are not on feature/all)

Each one is in its unit's "split fix-ups" commit, with the reason in the commit message.

- Held-back material and references to it:
  - the `wsmg sip` dispatch line and help text;
  - the `wsm-sip.sh` entry in `scripts/build-guest-bundle.py`;
  - the `wsm-sip` row in `docs/guest-bundle.md`;
  - "held back" notes in `docs/unattended-grants.md` and `docs/mac-mode.md`;
  - the csr-active-config part of `tests/guest/test_fat_csr.py`;
  - the README Screenshots section;
  - Markdown links and images whose target is held back (unlinked or removed).
- The redactions above.
- Links to files or headings that only arrive with a later unit. These are plain text, or lose their `#anchor`, until
  the unit that adds the target restores them; units 09, 18, 21, 22, 23, 24, 25 have such links. On the last unit every such link is
  back as on `feature/all`.
- Unit 02 and unit 04: one missing standard include in a test each (`<cstring>`, `<algorithm>`). MSVC's headers
  provide these transitively, libstdc++'s do not. The same tests fail to compile under MinGW on `feature/all`.
- Unit 09: `tests/guest/mock/plutil`, added as `5a359a4` left it, because this unit's tests use it.
- Unit 22: a wsmfile test fixture is kept; on `feature/all` `d187d95` removes it only as a side effect of the canvas
  branch.
- Unit 29: shellcheck fixes in `src/wsm-guest/wsmg/wsmg` (a one-item `for` loop becomes an `if`) and
  `src/wsm-guest-agent/build-all.sh` (a `disable=SC2016` comment for a deliberate literal). On `feature/all`, commit
  `036dec6` makes CI's guest job fail shellcheck.

Commits moved to a unit other than their feature's, because of what they depend on:
- `773a07b` ("restore job_command closing brace", a fix of a storage merge) moved from unit 08 to unit 14.
- `36ef144` (a path fix in code that `d187d95` adds) moved from unit 19 to unit 22.
- `7e50a88` (window-mode routes added to the threaded API handler) moved from unit 24 to unit 25.
- `8b3ee7e` (keep the Mac awake under `wsm exec`, which uses the wake proxy) moved from unit 27 to unit 28.
- `mini_json.hpp` from `1541e4b` (unit 09) ships with unit 08, which includes it.

Unit order follows the history where features were built on top of each other:
- the wsmd API unit (25) comes after Mac Mode (23) and window mode (24);
- loopback wake (28) comes after the host governor and idle unit (27).

### Files resolved by hand

The three-way replay could not produce these versions. Each is a historical version of the file with a later
unit's change taken out by hand (in the unit's main commit, not as a fix-up):
- `src/wsm-runtime/src/runtime_host.cpp` in unit 19: c290f99's version without the second-display lines of 3773e26 (unit 26).
- `src/wsm-runtime/src/runtime_host.cpp` in unit 22: d60f1ff's version without the second-display lines of 3773e26.
- `src/wsm-runtime/src/runtime_host.cpp` in unit 24: f440b0d's version without the second-display lines of 3773e26.
- `src/wsm-runtime/src/runtime_host.cpp` in unit 25: 8055ea8's version without the second-display lines of 3773e26.
- `src/wsm-guest-agent/wsm_winshot.m` in unit 26: c826d5e's version with 036dec6's change undone (main, not winshot_main; wsm-agent comes in unit 29).

## How the branches are built

Units were chosen from the commit graph and the files each commit touches. Each unit's tree was then computed path by
path:

- **A file that only one unit touches** gets its final `feature/all` content in that unit.
- **A file deleted on `feature/all`** goes in the unit whose commit deletes it; earlier units keep `main`'s copy.
  For example, the WebView2 Manager is deleted in unit 12.
- **A file touched by several units** (228 such "hub" files):
  - Each unit's version starts from the newest historical version that contains only commits of that unit and earlier
    ones. Such a version already includes the merge resolutions made on `feature/all`.
  - The unit's remaining commits are then replayed onto it with a three-way merge.
  - Where that merge conflicts, the split first tries starting from a newer version and backing out the later
    units' commits, and takes that result only if every merge is clean (used 2 times).
  - Otherwise a line-matching fallback applies the change. This happened in 32 (file, unit) cases:
    - test lists (`tests/CMakeLists.txt`, `tests/guest/run-all.sh`);
    - one roadmap doc;
    - `wsm_cli.cpp` and `wsmd.cpp` in units 09–16, which the compile check builds and the suites exercise.

    They are listed for each unit: **review these**.
  - Where neither gives a correct file, the version was resolved by hand (see "Files resolved by hand").
  - The last unit that touches a hub file always takes its exact `feature/all` content.
  - A file created by a later unit is absent from earlier units, rather than being made up of fragments.

## Tests

The runs were per unit, on the unit's own tree.

- **Linux suites**, run as an unprivileged user as CI does:
  - `guest`: `tests/guest/run-all.sh`, including shellcheck (CI's guest job);
  - `hostmodel`: `tests/run-host-model-tests.sh`;
  - `bus`: `tests/bus/run.sh`;
  - `memory`: `tests/memory/run.sh`;
  - `winstub`: `tests/winstub/check.sh`;
  - `winui`: `tests/manager-winui/check.sh`, a type-check of the WinUI Manager against the real WinUI assemblies plus
    its pure unit tests, on .NET 8;
  - `installer`: `tests/wsm-stage-installer-tests.sh`.

  A suite that a unit does not have yet is not listed for it. The Objective-C syntax check inside the guest suite is
  skipped: no GNUstep or Apple SDK here.
- **Doc links:** `tools/check-doc-links.py` from `feature/all`, on every unit, including units before the one that adds
  the checker.
- **MinGW-w64 cross-build** (GCC 13, Ninja, keep going on errors), standing in for MSVC:
  - It compiles every native source it can, and links every binary that does not depend on a library containing one
    of the MinGW-only failures below.
  - "New errors" excludes failures that MinGW has and MSVC does not, which are the same on `main` and `feature/all`:
    - `cfapi.h` (Cloud Files) is missing;
    - C++/WinRT headers are missing;
    - WRL `Callback` in the old WebView2 Manager launcher;
    - `std::ifstream` opened from a `std::wstring` in `host_probe.cpp` and `fuse_server.cpp`.
  - A clean MinGW result is evidence, not proof, that MSVC builds the unit.
- **MSVC: not run.** This session cannot start GitHub Actions; see "At a glance". The CI each unit carries:
  - Before unit 10, a run has only the `windows` job: configure, build the native targets, run the headless ctest
    subset, check the project notices.
  - From unit 10, it also has the `guest` job, which is the same as the `guest` suite here.
  - From unit 12, the `windows` job also builds the WinUI Manager.
- **Not tested here:**
  - macOS code: Objective-C, kexts, guest scripts on a real Mac;
  - the QEMU patches;
  - anything that needs real hardware or a running VM.

  Those need the manual WSM testing that CI's own comment asks for.

## Newer commits on feature/all (not covered)

These 27 commits reached `feature/all` after the split point `e5a2828fd`, while this work was running. None of them is
in a `merge/*` branch. They can go in as further units on top of `merge/30-bluetooth`, split the same way, once
`feature/all` settles. Several of them change files of earlier units, for example `wsmd.cpp`, the guest bundle and
`wsmg`.

| Commit | Subject |
|---|---|
| `84b84f0` | qemu wsm-bt: start unplugged when the link is missing, plug in when it appears |
| `026ea19` | bluetooth: BtHost::create() says why it failed; the section logic is testable |
| `553292b` | wsmd: keep the Bluetooth link and camera mailbox until QEMU has come and gone |
| `368a3e1` | Adaptive memory: hold the balloon off as soon as a keep-awake lease exists (build starts starved otherwise) |
| `789f785` | guest: the Bluetooth scripts move to src/wsm-guest/agent as wsm-bt-*.sh |
| `d9317c9` | wsmg bluetooth: the Bluetooth scripts go through wsmg |
| `f75f0f4` | docs: Bluetooth, when macOS does not take the dongle; shipping BlueToolFixup |
| `b93ac46` | guest bundle: carry bt-diag.sh and oc-bluetooth.sh; oc-kexts.lock pins BlueToolFixup |
| `1fb1eb3` | guest trim: keep bluetoothd when a USB Bluetooth controller is attached |
| `7a5438d` | wsm-bt: oc-bluetooth.sh puts Lilu + BlueToolFixup and the Bluetooth NVRAM keys in OpenCore |
| `862b34e` | qemu: check-devices.sh compile-checks wsm-bt and wsm-uvc on Linux |
| `2338634` | wsm-bt: bt-diag.sh, read-only Bluetooth diagnostics to run in the Mac |
| `0754e79` | bluetooth: answer Broadcom vendor commands as a BCM20702 in ROM would |
| `38a4342` | wsm-bt: apple and intel identities; bluetooth, broadcom and composite layouts |
| `2f5a372` | wsm-bt: take HCI commands with any bRequest; record what macOS's USB side does |
| `814e993` | test_guest_bundle: the payload carries the sim mode's sources |
| `4d1abdb` | docs: wsm sim (iOS Simulator automation), permissions, and the payload tables |
| `1839e37` | wsm sim on Windows: a thin wrapper over wsmg sim, plus screenshot and fps |
| `a14014f` | wsm-agent sim: the iOS Simulator as a mode of wsm-agent, and wsmg sim |
| `3872344` | wsm_sim pure part: simctl JSON, device choice, window match, device points to screen points |
| `74b3fd0` | wsm_apps ui: windows and drag ops, --window raise, keycode typing, shared client round trip |
| `a2f403a` | qemu: wsm-bt and wsm-uvc include qemu/cutils.h for pstrcpy |
| `a3f2d23` | AGENTS.md: all Mac communication goes through wsmg / wsm-agent; exceptions need the user's yes |
| `3d1d5e8` | wsm build: room for any date in local_time (-Wformat-truncation at -O0/-O2) |
| `8077117` | wsm build: MacBuild builds in the Mac with live stage times, deltas and diagnostics |
| `e599978` | wsmd: keep-awake leases (/api/vm/busy) that the idle pause respects |
| `ef2d40d` | QEMU wsm-bt and wsm-uvc: include qemu/cutils.h for pstrcpy (they did not compile) |
