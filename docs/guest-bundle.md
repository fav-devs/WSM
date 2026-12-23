# The guest payload: `wsmg` and one versioned bundle

Every WSM file inside the macOS guest belongs to one versioned payload, and one multi-call tool, `wsmg`,
drives it. Before this, about twenty scripts and helpers were copied in one by one (`copy_to_guest` +
`zsh ~/Library/Caches/WSM/<script>`), each with its own install script and LaunchAgent. All of those still
work. The old names are now thin shims that run `wsmg`.

## Layout in the guest

```
~/Library/Application Support/WSM/guest/
    0.3.0/                       one directory per version, never changed after install
        wsmg                     the dispatcher/installer (POSIX sh)
        guest-manifest.json      version, min host version, content_id, sha256 of every file
        shims/                   the old names: wsm-trim.sh, wsm-grants.sh, wsm-guest-agent, ...
        src/...                  the guest sources and scripts, at their repository paths
        bin/...                  (optional) helpers compiled on a Mac, shipped prebuilt
        build/...                helpers compiled at install time (or copied from bin/)
    current -> 0.3.0             symlink, swapped atomically
    previous -> 0.2.9            what `wsmg rollback` returns to
    agents                       the user's enabled LaunchAgents (notify winshot apps companion watchdog)
    published                    what was published where (uninstall removes exactly these)
    install.log
~/bin/wsmg -> ~/Library/Application Support/WSM/guest/current/wsmg
```

### Published copies (TCC rule)

TCC keys grants on the executable's real path and signature. A helper run through a versioned path
would lose its grants on every update. So the TCC-relevant binaries are **copied** (not linked) to
stable paths, and each copy is replaced atomically, and only when its bytes changed:

| Built as | Published at | Identifier |
|---|---|---|
| `wsm-agent` (modes `winshot`, `apps`, `notify`, `netwatch`, `winbus`, `guest`, `sim`, `watchdog`) | `~/bin/wsm-agent` | com.wsm.agent |
| shims `wsm-guest-agent`, `wsm_notify`, `wsm_winshot`, `wsm_netwatch`, `wsm-winbus`, `wsm_apps`, `wsm-watchdog` | `~/bin/<same name>` | (forwarding shell scripts, see below) |
| `wsm_dropper` | `~/Library/Caches/WSM/wsm_dropper` | com.wsm.dropper |
| `WSM Companion.app` | `~/Applications/WSM Companion.app` | com.wsm.companion |
| `WSM Link Router.app` | `~/Applications/WSM Link Router.app` (only if the user installed it) | com.wsm.linkrouter |

### One executable: `wsm-agent`

Every compiled module that needs a macOS permission (Screen Recording, Accessibility, Post Event, Full Disk Access)
is a **mode of one executable**, `~/bin/wsm-agent` (source: `src/wsm-guest-agent/wsm_agent_main.m` dispatching to
`<mode>_main` in each module). The first argument selects the mode and the rest is that mode's command line, unchanged:

| Mode | Was | Run by |
|---|---|---|
| `wsm-agent winshot ...` | `wsm_winshot` | LaunchAgent `com.wsm.winshot` (`winshot serve --port 4445`), `wsmg winshot` |
| `wsm-agent apps ...` | `wsm_apps` | LaunchAgent `com.wsm.apps` (`apps watch`), `wsmg apps/menubar/ui` |
| `wsm-agent notify ...` | `wsm_notify` | LaunchAgent `com.wsm.notify` (`notify run`), `wsmg notify-tap` |
| `wsm-agent netwatch` | `wsm_netwatch` | `wsmg netwatch` (`sudo -n`, root, over the host's ssh) |
| `wsm-agent winbus ...` | `wsm-winbus` | LaunchAgent `com.wsm.winbus` (`winbus run --port 4445`) |
| `wsm-agent guest ...` | `wsm-guest-agent` | the host's reporter (`guest pump`), `wsmg pump/bridge/drain/cmd/route/emit-url` |
| `wsm-agent watchdog ...` | `wsm-watchdog` | LaunchAgent `com.wsm.watchdog` (`watchdog run`), `wsmg watchdog` ([guest-watchdog.md](guest-watchdog.md)) |

`wsm-agent <mode> --help` prints that mode's usage; `wsm-agent self-check [--request]` prints the modes compiled in and
which permissions this executable has (`screen=... accessibility=... postevent=...`); `--request` triggers the prompts.

Why: TCC attaches a grant to one signed executable (path + designated requirement), so four programs needed
nine grants, and each new helper another round of clicks. With one executable, each permission is granted once,
for one path (`grants/grants.conf` lists `wsm-agent` for the four services, one csreq) and survives rebuilds
(same identifier `com.wsm.agent`, same signing identity).

Rules:
- The LaunchAgents keep their separate jobs (isolation: a crash in one mode does not take the others down) but each
  runs `~/bin/wsm-agent <mode> ...` itself. **A script that execs wsm-agent is not enough**: TCC checks the real
  executable of the process, so plists and `wsmg` exec the real `~/bin/wsm-agent`.
- The old names (`~/bin/wsm_winshot`, `wsm_notify`, `wsm_apps`, `wsm_netwatch`, `wsm-winbus`, `wsm-guest-agent`,
  `wsm-watchdog`) are small forwarding shell scripts (`exec "$(dirname "$0")/wsm-agent" <mode> "$@"`) written by
  `build-all.sh`, for older callers and people. `wsmg` falls back to a separate old helper only when no `wsm-agent` is installed.
- A new compiled module is a new **mode** (rename its `main` to `<mode>_main`, add a row to `kModes` in
  `wsm_agent_main.m`, add its sources to `build-all.sh`), never a new executable.
- Left separate on purpose: `wsm-memd` (root LaunchDaemon with its own core and tests, holds no TCC grant),
  `wsm_dropper`, `wsm_session` (no grant), and the two app bundles (`WSM Companion.app`, `WSM Link Router.app`:
  bundles have their own identity and Launch Services role).

Every helper is signed with the stable "WSM Dev Signing" identity (`wsmg signing`), so a rebuild keeps
the same designated requirement. Without that identity, helpers are signed ad hoc, and `wsmg doctor`
warns that grants will not survive updates.

## `wsmg` commands

`wsmg help` prints the full list. The payload commands are:

| Command | What it does |
|---|---|
| `install [--from DIR] [--host-version V] [--expect-content-id ID] [--no-build\|--rebuild] [--force] [--enable a,b] [--disable a,b]` | Install the payload in DIR (default: the one `wsmg` runs from). See the steps below. |
| `rollback` | Make `previous` current again, republish, reload the agents |
| `doctor [--quick] [--json]` | Check the version link, manifest, payload hashes, build, `~/bin/wsmg`, agents, signatures, toolchain and outbox. Each check is `ok`, `warn` or `fail`; any `fail` gives exit 1 |
| `status [--json]` | `{"installed":true,"version","content_id","min_host_version","previous","built","agents":[...]}` or `{"installed":false}` |
| `uninstall [--purge]` | Remove the agents, the published copies, `~/bin/wsmg` and the payload. The link router restores the previous default apps. `--purge` also removes the outbox, the command spool and `host-windows.json` |
| `agents list\|enable NAME\|disable NAME` | `notify`, `winshot`, `winbus`, `apps`, `companion`, `watchdog` (default: apps, companion, watchdog). An older install gets `watchdog` added once on update, unless the user turned it off |
| `watchdog [status\|history\|top\|scan\|config\|set\|test-notify\|on\|off\|log]` | The guest watchdog: crashes, panics, crash loops, load ([guest-watchdog.md](guest-watchdog.md)) |
| `build [--out DIR]` | Compile the helpers (`src/wsm-guest-agent/build-all.sh`) |
| `settings [list\|--json\|get ID\|set ID VALUE\|run ACTION]` | The switches (notifications, notify-content, links, apps, companion, memory-headroom, memory-shrink, watchdog) and actions (restart-helpers, doctor); docs/wsm-menu.md |
| `menu` | The same as a numbered menu in a terminal |
| `session-menu install\|remove\|status` | WSM Companion for the full-session account (system-wide copy + LaunchAgent); needs passwordless sudo |
| `fs status [--json]\|mount\|unmount` | The Windows drive over wsmfs (kext, PCI device, mount, LaunchDaemon) |
| `memory status [--json]\|setup [--json] [--force]\|doctor [--json]\|kext [status\|install]\|enable\|disable\|set KEY VALUE\|config\|sample\|dry-run` | Adaptive memory: the `com.wsm.memd` LaunchDaemon (wsm-memd) that sizes WsmBus.kext's balloon. `setup` checks every piece and enables when all are OK (run by `wsmg install`); `kext install` puts the shipped WsmBus.kext into OpenCore; `enable`/`disable` need passwordless sudo; docs/adaptive-memory.md#setup |
| `sip status [--json]\|off [--value V]\|on` | System Integrity Protection in the VM: OpenCore's `csr-active-config` (off = 0x67), from the next start; `status --json` gives the configured and the running state. Needs passwordless sudo (it does the `sudo -n`); no OpenCore is exit 8. Also `--relax`/`--restore` for unattended grants. [sip.md](sip.md) |
| `glass status [--json]\|on\|off` (also `full\|reduced`) | Visual effects (Liquid Glass and transparency), the user's setting (`wsm glass`, the Manager's toggle): `on` = `full` (the default), `off` = `reduced`. Runs as the user, no sudo (`src/wsm-guest/agent/wsm-glass.sh`). Keeps the setting in `~/Library/Application Support/WSM/transparency` (`full` or `reduced`; absent or anything else is full); `on`/`off` also write macOS's `com.apple.universalaccess reduceTransparency` (best effort: macOS may protect that domain) and `ReduceTransparencyEnabled` + `EnhancedBackgroundContrastEnabled` in every simulator device that has booted once (booted ones through `xcrun simctl spawn`, shut-down ones in their plist), each device recording the mode in `data/Library/Preferences/.wsm-transparency`. The last line of stdout is `{"setting":"full","macos":"full\|reduced\|unknown","simulators":N,"simulators_reduced":N}`. `trim` (macOS, each connect) and `sim-tune` (each booted device whose marker differs, printing `GLASS <udid> full\|reduced`) follow the same file. Exit 0 ok, 1 setting not saved, 2 usage. Apps pick it up when reopened (or log out and in); simulator apps when relaunched. [glass.md](glass.md) |
| `config`, `lib-inspect`, `lib-meta`, `lib-pkg`, `lib-update` | wsm.toml `[guest]` and the app library scripts, called by the host |
| `dev session\|metro\|hmr-probe\|probe\|version ARGS` | `wsm dev`'s Mac helper (`src/wsm-guest/dev/wsm-dev.mjs`, Node.js; no macOS permission, so not a `wsm-agent` mode), run by `wsm.exe` over ssh. Finds Node 22+ in `~/.local/bin`, Homebrew or `/usr/local/bin` (`WSMG_DEV_PATH` replaces that list); exit 3 without Node, 4 when it is older, 127 when the helper is missing. Its long-running commands push lines and end when stdin closes; [wsm-dev.md](wsm-dev.md) |
| `version [--json]`, `commands` | |

### Install steps (atomic, with rollback)

1. **Check the payload.** Every manifest file must be present with its size and sha256, the paths must
   be safe, and the `content_id` is recomputed. `--expect-content-id` must match, and
   `--host-version` must be at least `min_host_version`. Exit 3 or 4 if not; nothing is touched.
2. **Lock.** `mkdir .lock` holds the install lock; it records the pid.
3. **Stage.** Copy into `.stage-<ver>-<pid>`, check again, then build: `bin/` if the payload has it and
   `--rebuild` is not given, otherwise `build-all.sh`. The build runs in a space-free temp copy because
   "Application Support" has a space. If `wsm-agent` (`wsm-guest-agent` in older payloads) does not build, exit 6 and nothing changes.
   Any other helper that fails is reported, and the install goes on without it.
4. **Swap.** Rename the staged directory to `<ver>`. Point `previous` at the old current, then point
   `current` at the new version (`mv -fh`).
5. **Publish** the stable copies (above), write the enabled LaunchAgents with paths rewritten to `$HOME`,
   and reload only the agents whose plist or binary changed. Register changed app bundles with
   LaunchServices and `pbs -update`.
6. **Self-check** with `doctor --quick`. If it fails and an older version is on disk, roll back to it
   automatically (exit 7).
7. **Clean up.** Keep only `current` and `previous`.

Installing the same `content_id` again republishes and rechecks; it does not rebuild. `--force` rebuilds.

## The bundle the host ships

`scripts/build-guest-bundle.py` writes `dist/guest/`:

- `wsm-guest-<version>.zip`: one top directory `wsm-guest-<version>/`.
- `wsm-guest.json`: `{"version","content_id","min_host_version","zip","zip_sha256","zip_size"}`.

The version comes from `src/wsm-guest/wsmg/VERSION`, and `MIN_HOST_VERSION` from the file of that name.

The build is deterministic:
- files are sorted, and dated 1980-01-01;
- modes come from rules (`*.sh`, shims and `wsmg` are 755, everything else 644), not from the checkout;
- text is normalised to LF.

So a Windows checkout gives the same `content_id` as a Linux one (`tests/guest/test_guest_bundle.py`).
`--prebuilt DIR` adds helpers compiled on a Mac as `bin/`. A space in a top-level name is stored as
`+` ("WSM+Companion.app"), because payload paths never contain spaces and `wsmg` reads the manifest with
`sed`; `wsmg` restores the name after copying.

`guest-manifest.json` has a fixed one-entry-per-line layout, so `wsmg` can read it without a JSON parser:

```
{
  "schema": 1,
  "name": "wsm-guest",
  "version": "0.3.0",
  "min_host_version": "0.2.6",
  "min_macos": "26.0",
  "content_id": "<sha256>",
  "files": [
    {"path": "shims/wsm-trim.sh", "mode": "755", "size": 123, "sha256": "<hex>"},
    ...
  ]
}
```

`content_id` = sha256 of the lines `"<sha256> <mode> <path>\n"`, sorted by path (byte order).

## Host side: automatic update

Code: `src/wsm-runtime/src/guest_bundle.{hpp,cpp}` (pure and portable). Tests:
`tests/wsm_guest_bundle_tests.cpp`, which on POSIX also runs the real builder, install script and `wsmg`
end to end.

Steps when the guest becomes reachable:

1. `Updater::load_index()` reads `<install>\guest\wsm-guest.json` and validates it. The version must be
   semver; the hashes must be hex; the zip name must be `wsm-guest-<version>.zip`.
2. `Updater::query()` runs `status_command()` over ssh (`run_guest_script_stdin`). The command is
   `~/bin/wsmg status --json`, or `{"installed":false}` when there is no wsmg.
3. `decide()` (in this order):

   | Condition | Result |
   |---|---|
   | no bundle on the host | `no_bundle` |
   | `kWsmVersion < min_host_version` | `host_too_old` |
   | ssh failed | `guest_unreachable` |
   | not installed | `install` |
   | same `content_id` | `none` (unless forced) |
   | anything else, including a newer guest version | `install` (the host's bundle is what it was tested with) |

4. To install, `verify_zip()` checks the size and sha256. `copy_to_guest(zip,
   "Library/Caches/WSM/inbox/<zip>")` copies it, and `install_script()` runs over ssh. The script:
   - checks the zip's sha256 again;
   - unpacks it with `ditto -x -k` into `mktemp -d`;
   - runs `wsmg install --from <tmp>/wsm-guest-<v> --host-version <kWsmVersion> --expect-content-id <id>`;
   - deletes the zip and the temp dir whatever happens.

   Its exit code is wsmg's: 0, 3 (rejected), 4 (host too old), 6 (build failed), 7 (rolled back).

### When wsmd updates the guest

`AsyncUpdater` runs every job on its own worker thread, one at a time, so neither the HTTP loop nor the
tray waits for ssh or a build (an install can compile for minutes). wsmd starts an update about 30 s
after each connect, once per connection, unless provisioning is running or
`<install>\runtime\config\guest-auto-update-off` exists. The script timeout is 20 minutes.

### Endpoints

| Method + path | Response |
|---|---|
| `GET /api/guest/status` | the last document a check or update produced, plus `"busy":bool` and `"checked_ms"` (Unix ms; 0 = never). Before the first job: `"action":"unknown","reason":"not checked yet"`. The document: `{"host_version","bundle":{version,content_id,min_host_version}\|null,"guest":{reachable,installed,version?,content_id?,previous?,built?,agents?},"action":"none\|install\|host_too_old\|no_bundle\|guest_unreachable","reason","last":{ran,exit_code,message}\|null}` |
| `POST /api/guest/check` | starts a check (no install). 202 `{"ok":true}`; 409 when a job is running |
| `POST /api/guest/update` | body `{"force":bool}` (optional). Starts the decision and, when needed, an install. 202; 409 busy; 400 bad body. Poll `GET /api/guest/status` until `busy` is false, then read `action`, `reason` and `last` |

Wrong methods get 405. `Updater::handle_api` is the synchronous form of the same endpoints (tests, tools).

### Manager

Settings > General has a "WSM tools in macOS" row, under "Install updates automatically" (`GuestCard` in
`src/wsm-manager-winui/Sections/GeneralSection.xaml`; texts and buttons from `MacApps.Guest`, unit-tested in
`tests/manager-winui`). It shows the installed version and the plan from `GET /api/guest/status`: up to date, ready to install, macOS not running,
host too old, or no bundle. "Check now" posts `/api/guest/check`; "Update" (or "Install") posts
`/api/guest/update`; "Reinstall" (only when up to date) posts `{"force":true}` after a confirm. While `busy` the
row polls every 1.5 s. A failed last install is shown with its message.

### Where it is wired

- `src/wsm-runtime/src/wsmd.cpp`: `gb::AsyncUpdater guest_updater(<install>\guest, kWsmVersion)`,
  `Io.exec` = `run_guest_script_stdin`, `Io.copy` = `WindowStreamer::copy_to_guest`; the routes run before
  the main chain; shutdown waits for a running job.
- `packaging/build-release.ps1` runs `scripts/build-guest-bundle.py --out <stage>\guest` (with
  `-GuestPrebuilt <dir>` for helpers built on a Mac). Without python it warns and ships no payload; the
  status then reports `"bundle": null` and `no_bundle`. `wsm-setup.iss` installs the whole stage, so
  `guest\` lands in `<install>\guest\`.

## Migration: old file -> wsmg subcommand

The repository scripts stay where they are and keep working: the host still copies and runs them today.
In the payload, each old name is a shim, `shims/<old name>`, that runs `wsmg <subcommand> "$@"`.

| Old file | wsmg subcommand | Host call without the bundle -> with it |
|---|---|---|
| `src/wsm-guest/agent/wsm-trim.sh` | `wsmg trim` | copy + `zsh ~/Library/Caches/WSM/wsm-trim.sh` -> `~/bin/wsmg trim` |
| `src/wsm-guest/agent/wsm-desktop.sh` | `wsmg desktop on\|off\|sync on\|sync off\|status` | copy + `zsh .../wsm-desktop.sh on` -> `~/bin/wsmg desktop on` |
| `src/wsm-guest/agent/wsm-icon-masters.sh` | `wsmg icons OUT [APP..]` | |
| `src/wsm-guest/agent/wsm-system-icons.sh` | `wsmg system-icons OUT.tar` | copy + `zsh .../wsm-system-icons.sh X` -> `~/bin/wsmg system-icons X` |
| `src/wsm-guest/agent/wsm-app-check.sh` | `wsmg app-check APP` | copy + run -> `~/bin/wsmg app-check APP` |
| `src/wsm-guest/agent/wsm-install.sh` | `wsmg install-app FILE ICONDIR` (`--builtin ...` too) | copy + run -> `~/bin/wsmg install-app ...` |
| `src/wsm-guest/agent/wsm-shrink.sh` | `wsmg shrink [--leftovers-only]` | copy + `taskpolicy -b zsh .../wsm-shrink.sh` -> `taskpolicy -b ~/bin/wsmg shrink` |
| `src/wsm-guest/agent/wsm-sim-tune.sh` | `wsmg sim-tune` | copy + run -> `~/bin/wsmg sim-tune` |
| `src/wsm-guest/agent/wsm-fullsession-account.sh` | `wsmg fullsession-account` | |
| `src/wsm-guest-agent/grants/wsm-grants.sh` | `wsmg grants ARGS` | |
| `src/wsm-guest-agent/grants/wsm-sip.sh` | `wsmg sip ARGS` | runs as root (`sudo -n` in wsmg); [sip.md](sip.md) |
| `src/wsm-guest-agent/grants/wsm-signing.sh` | `wsmg signing ARGS` | |
| `src/wsm-guest-agent/grants/wsm-sign-file.sh` | `wsmg sign-file FILE ID` | |
| `src/wsm-guest/firstboot/wsm-firstboot.sh` | `wsmg firstboot` | |
| `src/wsm-guest/firstboot/wsm-stage-firstboot.sh` | `wsmg stage-firstboot ARGS` | |
| `src/wsm-guest/provision/wsm-network-setup.sh` | `wsmg network-setup ARGS` | |
| `src/wsm-guest/agent/wsm-timezone.sh` | `wsmg timezone ZONE` | copy + run -> `~/bin/wsmg timezone ZONE` (the host's time zone, at each connect) |
| `src/wsm-guest/macos27/wsm27-build.sh` | `wsmg macos27 build STEP\|status STEP\|log STEP\|ipsw` | root (`sudo -n` in wsmg); was copied to `~/Library/Caches/WSM/macos27` and run with `sudo -n bash` in WSM 0.2.8; [macos27.md](macos27.md) |
| `src/wsm-guest/macos27/wsm27-apps.sh` | `wsmg macos27 apps start GB\|status` | root, in 27: 26's apps, copied in the background from its read-only mounted volume; was copied and run by hand in WSM 0.2.9 |
| `src/wsm-guest/macos27/wsm27-remove-26.sh` | `wsmg macos27 remove-26 [--apply]` | root; was copied and run by hand in 0.2.8 |
| `src/wsm-guest/macos27/wsm27-tune.sh` | `wsmg macos27 tune` | root; in a 27 with no payload yet, the copy in 27's `/Library/WSM` (below) |
| `src/wsm-guest-agent/install-notify.sh` | `wsmg notify ARGS` (+ `wsmg agents enable notify`) | |
| `src/wsm-guest-agent/link_router/install-link-router.sh` | `wsmg link ARGS` | |
| `src/wsm-guest-agent/build-all.sh` | `wsmg build` | |
| `src/wsm-guest-agent/install-in-guest.sh`, `build-notify.sh` | `wsmg install` / `wsmg build` | |
| `~/bin/wsm-guest-agent pump\|bridge\|drain\|cmd\|route\|emit-url` | `wsmg pump` etc. (the shim passes everything through) | the reporter keeps calling `~/bin/wsm-guest-agent pump` (published copy) |
| `~/bin/wsm_notify` | `wsmg notify-tap ARGS` (= `wsm-agent notify ARGS`) | |
| `~/bin/wsm_winshot` | `wsmg winshot ARGS` (= `wsm-agent winshot ARGS`) | |
| `~/bin/wsm_netwatch` | `wsmg netwatch` (sudo -n inside; = `wsm-agent netwatch`) | `sudo -n ~/bin/wsm_netwatch` -> `~/bin/wsmg netwatch` |
| `~/bin/wsm_apps` | `wsmg apps`, `wsmg menubar` (`apps-raw` for the shim; = `wsm-agent apps`) | |
| `~/bin/wsm-agent MODE ARGS` | `wsmg agent MODE ARGS` | |
| `~/bin/wsm-watchdog` (a separate signed binary, com.wsm.watchdog, before it was merged) | `wsmg watchdog ARGS` (= `wsm-agent watchdog ARGS`) | LaunchAgent `com.wsm.watchdog` runs `wsm-agent watchdog run` |
| `wsm_session`, `~/Library/Caches/WSM/wsm_dropper` | `wsmg session ARGS`, `wsmg dropper X Y FILE..` | |
| (new) | `wsmg open-on-windows PATH`, `wsmg launch-on-windows KIND TARGET`, `wsmg companion open\|quit\|status` | |
| (new) | `wsmg sim list\|boot\|tap\|swipe\|scroll\|type\|home\|screenshot\|geometry\|fps` (= `wsm-agent sim`, [ios-simulator.md](ios-simulator.md)) | `wsm sim ...` runs `~/bin/wsmg sim ...` |
| (new) | `wsmg dev ARGS` (`wsm dev`'s Mac helper) | `wsm.exe` runs `[ -x "$HOME/bin/wsmg" ] \|\| exit 199; exec "$HOME/bin/wsmg" dev ...`; there is no copied fallback (an older payload is reported, and wsmd updates it) |
| `src/wsm-guest/agent/wsm-guest-config.sh` | `wsmg config check\|apply` (operations on stdin) | copy to `~/Library/Caches/WSM/lib` + `sh .../wsm-guest-config.sh` -> `wsmg config` when it has the command |
| `src/wsm-guest/agent/wsm-lib-{inspect,meta,pkg,update}.sh` | `wsmg lib-inspect\|lib-meta\|lib-pkg\|lib-update ARGS` | the same: `prefer_wsmg` in `wsm/app_library_api.hpp` |
| `packaging/qemu/virtio-fs-wsm/real-mac/wsmfs-mount.sh` + its LaunchDaemon | `wsmg fs status\|mount\|unmount` | the daemon itself is still installed by `install-real-mac.ps1` |
| (new) `src/wsm-guest/agent/wsm-bt-diag.sh`, `wsm-bt-opencore.sh`, `wsm-bt-usbmap.sh` | `wsmg bluetooth status\|diag [MINUTES]\|ports\|nvram\|install [DIR] [--boardid]\|usbmap\|remove` (sudo -n inside for all but `diag` and `ports`) | not called by the host yet (docs/virtual-devices.md) |
| LaunchAgents `com.wsm.notify`, `com.wsm.winshot` (installed by hand) | `wsmg agents enable notify\|winshot` (plists generated, marked `generated by wsmg`) | |

The host calls in the right-hand column go through `WindowStreamer::run_guest_tool` (pure part:
`wsm/guest_tool.hpp`, tested by `tests/wsm_guest_tool_tests.cpp`, which also runs the commands under
`/bin/sh` with a fake `$HOME`):

- once per connection, `[ -x "$HOME/bin/wsmg" ]` decides which form is used;
- with wsmg, nothing is copied and the command is `[ -x "$HOME/bin/wsmg" ] || exit 199; [prefix]"$HOME/bin/wsmg" <sub> ARGS`;
- without it, the script is copied to `~/Library/Caches/WSM/` and run with `zsh`, as before;
- a wsmg run that exits 199 (wsmg gone) or 127 (wsmg found its payload broken) is followed by the copied
  script, and the rest of that connection uses the copied scripts.

Callers: trim, desktop (`on`/`off`/`sync on`/`sync off`), system-icons, app-check, sim-tune, shrink
(the start-up leftovers pass with `taskpolicy -b`, and the maintenance pass), and install-app (both the
`--builtin` form, still sent as a base64 pipe, and the inbox form, whose copied file is removed unless the
fallback still needs it). The other rows are run by the guest itself or by setup, not by these calls.

## What is in the payload, and what is not

Every file WSM runs inside a set-up Mac comes from the payload, so a new Mac gets all of it from one
`wsmg install` (the host does that after each connect). Checked against the repository on `feature/all`:

| Part | In the payload | How it runs |
|---|---|---|
| zsh/sh scripts in `src/wsm-guest/agent` (trim, desktop, icons, app check and install, shrink, simulator tuning, full-session account, `wsm.toml` `[guest]`, the app library) | yes | `wsmg <command>` |
| first boot, network setup | yes | `wsmg firstboot`, `wsmg stage-firstboot`, `wsmg network-setup` |
| the macOS 27 build: `src/wsm-guest/macos27` (build, apps, remove-26, tune, first-login watchdog and its LaunchDaemon) and `provision/wsm-offline-setup.sh`, which its data step runs on 27's Data volume | yes | `wsmg macos27 ...` (root); [macos27.md](macos27.md) |
| compiled helpers: `wsm-agent` (modes winshot, apps, notify, netwatch, winbus, guest, sim, watchdog), wsm_session, wsm_dropper | yes (sources; built at install, or prebuilt) | published copies, `wsmg pump/winshot/apps/ui/sim/...`, `wsmg agent MODE` |
| apps: WSM Companion, WSM Link Router | yes | `wsmg companion`, `wsmg link` |
| TCC grants, SIP, signing | yes | `wsmg grants/sip/signing/sign-file` |
| wsmfs boot mount (script + LaunchDaemon) | yes | `wsmg fs` |
| wsm-memd (adaptive memory) and the bus client it uses | yes (sources; built at install) | `wsmg memory` (root LaunchDaemon `com.wsm.memd`) |
| WsmBus.kext (prebuilt `bin/WsmBus.kext`) and `inject-kext.sh` | yes (kext only with `--prebuilt`) | `wsmg memory kext` |
| Bluetooth: `src/wsm-guest/agent/wsm-bt-diag.sh`, `wsm-bt-opencore.sh`, `wsm-bt-usbmap.sh` (Lilu and BlueToolFixup themselves only as prebuilt `bin/`, not yet shipped) | yes (scripts) | `wsmg bluetooth [status\|diag\|ports\|nvram\|install\|usbmap\|remove]` |
| `wsm dev`'s Mac helper (`src/wsm-guest/dev/wsm-dev.mjs`) | yes | `wsmg dev` (with Node 22+; [wsm-dev.md](wsm-dev.md)) |

Outside it on purpose:

| Part | Why |
|---|---|
| `src/wsm-guest/provision/wsm-offline-setup.sh` (setup's copy), `wsm-stage-installer.sh` | They run in the macOS installer or Recovery, before the Mac exists, so before anything can be installed into it. The payload carries a copy of `wsm-offline-setup.sh` for the macOS 27 build only. |
| What the macOS 27 build puts into 27 before its first start: `/Library/WSM/first-login-watchdog.sh`, `wsm27-tune.sh`, `wsm27-remove-26.sh` and the LaunchDaemon `/Library/LaunchDaemons/com.wsm.firstlogin.plist` (run once at 27's first boot) | Same reason as first boot: macOS 27 has no payload until WSM installs one there after it is up. They are copies the payload's `wsmg macos27 build data` lays down, like `wsmg stage-firstboot` does for 26; not a separate helper with its own permissions. After the payload is in 27, `wsmg macos27 tune` and `remove-26` run the payload's own copies. |
| Kexts: `src/wsm-fs-client` (WsmFsClient), `src/wsm-fs-kext`, `src/wsm-probe-kext` | A kext is loaded from OpenCore, which the host edits; it needs the Kernel Debug Kit to build and SIP rules to load. `wsm-fs-kext` and `wsm-probe-kext` are experiments. `wsmg fs status` reports whether WsmFsClient is loaded. |
| WSM bus (WsmBus.kext, libwsmbus, wsmbusctl, the audio HAL plug-in, the camera extension) | Branch `feature/wsm-bus`, not merged into `feature/all` yet. Its user-space parts (libwsmbus, wsmbusctl, the HAL plug-in bundle, the camera extension app) belong in the payload once it is; the kext goes the same way as WsmFsClient. |

## Not verified (needs a Mac)

The following have not been run on a Mac or built on Windows:
- the wsmd wiring above (checked with a MinGW syntax-only compile, not built with MSVC or run);
- `mv -fh` link swaps on APFS;
- `launchctl bootstrap` of the generated plists;
- `ditto -x -k`;
- codesign with the WSM identity;
- `pbs -update`.

On Linux, `tests/guest/test-wsmg.sh` covers everything else with mocks: clang, launchctl, codesign,
plutil and zsh; a `$HOME` with a space; tampered payloads; failed builds; auto-rollback; prebuilt payloads;
the agents; and uninstall.
