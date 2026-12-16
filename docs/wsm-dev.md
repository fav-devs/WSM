# `wsm dev`: a fast JS loop for React Native and Expo apps

A native iOS build of an Expo app in the Mac takes about 24 minutes. Most days only JavaScript changes, and
JavaScript needs no native build: a **development client** (the app built once with `expo-dev-client`) loads its
JavaScript from Metro and hot-reloads it. `wsm dev` sets that loop up and keeps it running:

1. it installs the app's dev client in the iOS Simulator, reusing an earlier build when the app's **native
   fingerprint** has not changed and building one (with macbuild) when it has;
2. it starts **Metro** on Windows (the default) or in the Mac, and keeps the Mac's copy of the project in step
   with the Windows folder you edit;
3. it opens the app in the simulator on Metro's URL and keeps it open, and keeps the Mac from idle-pausing;
4. it shows one status line, and picks everything up again when the Mac sleeps and wakes, when Metro dies or when
   the app is closed;
5. when a change touches native code (`package.json`, `app.json`, `ios/`, config plugins, ...) it checks the
   fingerprint again and rebuilds the dev client only if the fingerprint changed.

Status: **not yet run on a Windows PC with a Mac guest.** The decision logic is unit-tested on Linux
(`tests/wsm_dev_loop_tests.cpp`), the Mac helper is tested with Node on Linux against fake `xcrun`, `macbuild`,
`caffeinate` and `plutil` (`tests/dev/wsm-dev.test.mjs`), `wsmg dev` with the guest payload tests
(`tests/guest/test-wsmg.sh`), and the two halves are tested against each other over pipes
(`tests/wsm_dev_protocol_tests.cpp`). The Windows plumbing (`src/wsm-runtime/src/dev_cli.inc`: processes, the file
watcher, wsmd's event stream, Metro on Windows, ssh) is compile-checked with MinGW only. The Metro latency numbers below were measured
with a real Expo app and a real Metro, on Linux, not on the target. See [What has been tested](#what-has-been-tested).

## Quick start

On Windows, in the project's folder (on a drive shared with the Mac, such as `C:\src\myapp`):

```
npm install                 once, so Windows has node_modules for Metro (Node.js 22+ on Windows)
wsm dev                     project name = folder name; or: wsm dev myapp
```

The first run takes a while: the Mac copy gets its own `node_modules`, and if no dev client with this
fingerprint has been built yet, macbuild builds one (about 24 minutes warm). Later runs take seconds.

```
myapp  metro windows:8081 ready  app running (iPhone 17)  native 3f9a2c1  synced 412 (4 ms)
```

Save a file in your editor on Windows and the app in the simulator updates. Keys: **r** reloads the app,
**q** (or Ctrl+C) quits. Quitting stops Metro and the Mac helper, and leaves the app installed.

Needs: the Mac running in WSM with its guest payload installed (WSM installs and updates it by itself, about 30 s
after the Mac connects; see [guest-bundle.md](guest-bundle.md)), Node.js 22+ in the Mac (`~/.local/bin`, Homebrew
or `/usr/local/bin`), macbuild in the Mac for builds (`macbuild` on `PATH`), Xcode with an iOS simulator runtime,
and an `eas.json` profile that builds a development client for the simulator (below).

## Usage

```
wsm dev [PROJECT] [--src DIR] [--mac-dir DIR] [--metro windows|mac] [--port N] [--profile NAME]
                  [--simulator NAME|UDID] [--build] [--no-rebuild] [--no-open] [--no-sync] [--prune]
wsm dev bench [PROJECT] [--src DIR] [--runs N] [--file REL] [--port N]
```

| Option | Meaning |
|---|---|
| `PROJECT` | The project's name: macbuild's name for it and the Mac copy's folder. Default: the Windows folder's name. In a folder that is a different project, `wsm dev other` refuses (it would copy this folder over `other`'s Mac copy). |
| `--src DIR` | The Windows folder (default: the current folder, when it has a `package.json`). |
| `--mac-dir DIR` | The Mac copy. Default: the path macbuild has for the project, else `~/build/<PROJECT>`. |
| `--metro windows\|mac` | Where Metro runs. Default: what `wsm dev bench` measured on this PC, else Windows. |
| `--port N` | The first port to try for Metro (default 8081; the next free one is used). |
| `--profile NAME` | The `eas.json` build profile. Default: a development-client simulator profile (one named `simulator` first). |
| `--simulator NAME\|UDID` | The simulator. Default: a booted iPhone, else any booted device, else the newest iPhone. |
| `--build` | Build a new dev client even if one with this fingerprint exists. |
| `--no-rebuild` | When native code changes, say so on the status line, but don't build. |
| `--no-open` | Don't open the app (or reopen it when it closes). |
| `--no-sync` | The project is only in the Mac: no Windows folder, Metro in the Mac. |
| `--prune` | Delete files that only the Mac copy has (otherwise they are counted and left). |

Exit codes are the `wsm` ones ([mac-shell.md](mac-shell.md)): 0 after **q**, 2 for a usage error, 255 when the Mac
isn't reachable over ssh, 1 for anything else.

## How it works

```
 Windows                                            Mac (guest)
 ───────                                            ───────────
 C:\src\myapp  ──ReadDirectoryChangesW──▶ wsm.exe ──ssh: one session──▶ wsmg dev session   ──▶ ~/build/myapp
 (you edit here)                          │  (sync, control)             (writes, probe, deps,     (Mac copy: own
                                          │                               build, install, open)     node_modules,
 node.exe  Metro  127.0.0.1:8081 ◀────────┼──────── http://10.0.2.2:8081 ──── iOS Simulator         macbuild input)
 (default)                                │                                   dev client
                                          ├─ POST /api/vm/busy every 30 s ─▶ wsmd (no idle pause)
                                          └─◀ GET /api/events (state pushed) ── wsmd
```

### Nothing polls

Each piece says when something changes, and `wsm dev` sleeps in between:

| News | How it arrives |
|---|---|
| A file changed on Windows | `ReadDirectoryChangesW`, then 20 ms of quiet |
| The Mac rests, sleeps, wakes, shuts down; wsmd stops | wsmd's event stream, `GET /api/events` (state on change, a ping every 2 s; 8 silent seconds = wsmd gone) |
| The app ended (a crash, or you closed it) | The Mac helper waits on the app's process with `caffeinate -w` (the kernel's exit notification) and pushes `A stopped` |
| Metro is ready | The helper says `READY`; on Windows, each line Metro prints until then triggers one look at `/status` |
| Metro, the ssh session or a build ended | The process's handle (Windows) or its exit (Mac) |
| A build's progress | `tail -F` on macbuild's log, in the Mac |

The only timers are deadlines of `wsm dev`'s own: the 20 ms debounce, the 3 s quiet before a fingerprint check,
a restart's backoff, and the 30 s keep-awake post. After an open, the helper looks the app up in the simulator's
`launchctl list` until it has started (at most 10 s), once, and from then on only waits. An older wsmd without the
event stream (404) is asked for `/api/vm/status` every 2 s instead.

### The Mac helper

The Mac side is `src/wsm-guest/dev/wsm-dev.mjs`, part of WSM's guest payload ([guest-bundle.md](guest-bundle.md)),
run as `~/bin/wsmg dev <command>`. `wsmg dev` finds Node 22+ (`~/.local/bin`, Homebrew, `/usr/local/bin`, then the
ssh `PATH`) and runs the helper from the installed payload; nothing is copied into the Mac at run time. It needs no
macOS permission, so it is not a mode of `wsm-agent`. At the start of each session `wsm dev` runs `wsmg dev version`
and says what to do when the payload is missing (`~/bin/wsmg` not there yet), older than `wsm.exe` (no `wsmg dev`,
or an older helper), or the Mac has no Node 22+.

### The Mac copy

macbuild, the simulator and Xcode need the project on the Mac's own disk: the `~/Windows/C/...` share is slow for
`node_modules` and can't be written from the Mac. So the Windows folder stays the one you edit, and `wsm dev`
keeps a copy in the Mac (`~/build/<name>`, the folder macbuild builds from):

- At start, Windows sends a listing (size and modification time of each file), the Mac answers which files it
  needs and which it has that Windows doesn't; the needed files are sent, in one ssh stream.
- While running, `ReadDirectoryChangesW` reports each change; after 20 ms of quiet the batch is sent (written in
  the Mac to a temporary file, then renamed, so Metro never reads half a file). An overflow of the change buffer
  is followed by a full listing again.
- Files only in the Mac are left alone unless `--prune`, and only under top-level folders that Windows also has.
- Never copied, either way: `node_modules`, `.git`, `.expo`, `Pods`, `ios/build`, `android/build`, `dist`, `build`,
  `DerivedData`, `coverage`, editors' temporary files and the like (the list is `default_rules()` in
  `src/wsm-runtime/include/wsm/dev_loop.hpp`). Each side has its own `node_modules`: Windows' has Windows binaries.
- A `.wsmignore` in the project adds lines: `name` (a folder or file name anywhere), `dir/sub` (a path from the
  project root), `*.ext` (a suffix). Other globs are ignored rather than guessed.

Paths are checked on both sides: nothing absolute, no `..`, nothing that an ignore rule covers (the Mac refuses
it and says so in the log).

The Mac copy's dependencies are installed by the Mac helper (`bun`, `pnpm` or `yarn` with a frozen lockfile,
`npm ci`, else `npm install`) when `node_modules` is missing or `package.json` or the lockfile changed since the
last install (it keeps a stamp in `node_modules/.wsm-dev-deps`). A `node_modules` without the stamp is trusted.

### The dev client and the native fingerprint

Each time `wsm dev` starts, and after a change to a file that can change native code, the Mac helper computes the
app's native fingerprint with macbuild's `lib/fingerprint.mjs` (the project's own `@expo/fingerprint`, under the
build profile's `env`), and `wsm dev` compares it with the one it recorded when it installed the dev client:

| Situation | What happens |
|---|---|
| Installed in this simulator, same fingerprint | Nothing to do. |
| Different (or nothing installed), and macbuild has a build with this fingerprint | Install that build (seconds). |
| No build with this fingerprint | `macbuild <name> --profile <profile> --skip-unchanged`, then install. |
| Fingerprint can't be computed (no `@expo/fingerprint`) | Keep what is installed, with a warning; build only when nothing is installed or with `--build`. |
| `--no-rebuild` and native code changed | The status line says `native changed (--no-rebuild)`; the old dev client stays. |

The files that start a fingerprint check are `package.json`, lockfiles, `app.json`, `app.config.*`, `eas.json`,
`Podfile*`, and anything under `ios/`, `android/`, `plugins/`, `modules/`, `targets/` or `patches/`. A change to
`package.json`, a lockfile or `patches/` reinstalls the Mac copy's dependencies first. The check waits for 3 seconds
of quiet, so saving several files is one check. A rebuild runs in the background: Metro keeps serving the old dev
client until the new one is installed and opened.

The build is macbuild's own, run detached in the Mac (`~/.local/share/wsm/dev/<name>-build.log`), so a dropped ssh
connection does not kill it; `wsm dev` follows it again when it reconnects. If the project isn't registered with
macbuild, `wsm dev` registers it (`macbuild add <name> <dir>`); if the name is registered to another folder, it
stops and says so.

The build profile has to make a simulator development client. For example, in `eas.json`:

```json
{
  "build": {
    "simulator": {
      "developmentClient": true,
      "distribution": "internal",
      "ios": { "simulator": true }
    }
  }
}
```

### Opening the app

The app is opened with its dev-client link, `exp+<slug>://expo-development-client/?url=<Metro URL>` (`xcrun simctl
openurl`), so it goes straight to Metro without the launcher screen; an app without that scheme is launched and
connects to its last server. After each open the Mac helper finds the app's process (a simulator app is an ordinary
process of the Mac) and waits on it with `caffeinate -w`, which also keeps the Mac from idle-sleeping while the app
runs. When the app ends (it crashed, or you closed it) the helper pushes `A stopped`, and `wsm dev` opens it again
once Metro is ready. An app that ran for 30 s or more is reopened at once; one that keeps ending sooner (crashing at
start) is reopened after 1, 2, 4, ... 30 s. `--no-open` turns this off.

### Keeping the Mac awake, and coming back after it sleeps

While `wsm dev` runs it posts to the daemon's `/api/vm/busy` every 30 seconds (the same as `wsm exec`'s keep-awake),
so the idle pause doesn't stop the Mac under a running dev loop. The daemon also sees `metro` and `expo start` in the
Mac's process list (`kGuestWorkingCommand` in `runtime_idle.hpp`).

Whenever something it hears changes, `wsm dev` does the most urgent thing first (`next_action()` in
`dev_loop.hpp`):

1. the daemon is down: wait;
2. the Mac is paused, resting, sleeping or off: wait (it is not woken: you, or Windows' own sleep, did that);
3. the Mac is back after being gone: reconnect: a new ssh session, a full listing (changes made meanwhile are sent),
   Metro restarted if it died, the app reopened;
4. the ssh session died: start it again;
5. Metro died, or `metro.config.*`/`babel.config.*`/`.babelrc` changed: restart Metro;
6. native files changed: check the fingerprint;
7. the app isn't running: open it.

Restarts back off: 1, 2, 4, 8, 16, then every 30 seconds, so something that fails at once doesn't spin.

## Where Metro runs

The task was to put Metro where file watching is fastest and measure both:

- **Windows** (default): `node.exe` runs the project's own `expo start --dev-client --localhost` in the Windows
  folder, on 127.0.0.1 only (no firewall prompt, nothing on the LAN). The simulator reaches it at
  `http://10.0.2.2:8081`: QEMU's user-mode network gives the Mac `10.0.2.2` for the PC's loopback, so no tunnel is
  needed. `REACT_NATIVE_PACKAGER_HOSTNAME=10.0.2.2` makes Expo hand out URLs with that host and accept requests for
  it (checked with Expo SDK 58 / Metro 0.88: without it, Expo answers 403 to a non-loopback `Host`). The Mac copy is
  still kept in sync, for builds.
- **Mac**: the Mac helper runs the same command in the Mac copy, and the simulator uses `http://localhost:8081`.
  Every change goes Windows → ssh → the Mac copy → FSEvents → Metro.

### What was measured

Latency here is **file write → the hot update arriving at a client on Metro's `/hot` socket** (the same message the
app gets), with a real Expo app (`create-expo-app` blank, Expo SDK 58, Metro 0.88), touching `App.js` 15 and 25
times after a warm-up. The harness is `tools/dev-bench/local-bench.mjs`; it runs real Metro and the real Mac helper.

| Topology | Runs | min | median | p90 | max (ms) |
|---|---|---|---|---|---|
| Metro watches the edited folder ("Windows") | 15 | 164.9 | 188.8 | 195.0 | 200.3 |
| Metro watches a copy fed by the sync protocol ("Mac") | 15 | 188.0 | 195.3 | 210.2 | 225.3 |
| Metro watches the edited folder ("Windows") | 25 | 157.2 | 171.2 | 187.4 | 194.6 |
| Metro watches a copy fed by the sync protocol ("Mac") | 25 | 175.2 | 198.6 | 202.7 | 247.2 |

- Metro's own work (watch event, transform, HMR message) is about 160–190 ms of either path; the sync hop adds
  **about 7–27 ms at the median** and up to 50 ms at the tail.
- The first full bundle (3.9 MB) took 365–399 ms straight and 603–717 ms through the copy (its first build).
- The initial sync of the app (15 files outside `node_modules`) took 62–65 ms.
- From [networking.md](networking.md) and [native-storage.md](native-storage.md), measured on the target: the Mac
  reaches the host's loopback through QEMU's NAT with about 0.3 ms round trip and 125–172 MB/s, so loading a 4 MB
  bundle from Windows costs roughly 25–30 ms more than from `localhost`, once per full reload; hot updates are a few
  kilobytes.

**These numbers were taken on Linux (4 cores, Node 22), not on a Windows PC with a Mac guest**: both topologies ran
on one machine, so they measure Metro and the sync protocol, not Windows' file watcher, Defender's scanning of
`node_modules`, the guest's CPU or FSEvents in the guest. On the real target two things pull in opposite directions:
the sync hop and the ssh link favour Windows, while Defender and NTFS can make Metro's first crawl and transforms
slower on Windows than on APFS. Metro on Windows also leaves the Mac's CPU and memory to the simulator, and it uses
the host's cores, which are faster than the guest's.

So the default is **Windows** (`kDefaultMetro` in `dev_loop.hpp`), and the real answer comes from the PC itself:

```
wsm dev bench               in the project's folder
```

`wsm dev bench` runs Metro on Windows, then in the Mac, appends a comment to the app's entry file (`--file` to pick
another) `--runs` times (default 12) for each, measures the time from the write to the hot update at a client in the
Mac (the simulator's side of the network), restores the file, prints both and saves them in
`runtime\config\dev-bench.json`. `wsm dev` then uses the faster one, unless they are within 15 ms or 10% of each other
(then Windows). `--metro` always wins over the measurement.

```
file change -> hot update at the app's place in the Mac (ms)
                     n   median   p90
Metro on Windows    12    ...      ...    first bundle: B 200 <bytes> <ms>
Metro in the Mac    12    ...      ...    first bundle: B 200 <bytes> <ms>
wsm dev will run Metro on Windows on this PC: faster here: windows ... ms, mac ... ms (wsm dev bench)
```

Metro on Windows needs Node.js 22+ on Windows and `npm install` in the Windows folder. Without them `wsm dev` uses
Metro in the Mac and says why.

## Files and logs

| Where | What |
|---|---|
| `runtime\logs\dev-<name>.log` | `wsm dev`'s log: sync, Mac helper messages, dependency installs, build output |
| `runtime\logs\dev-<name>-metro.log` | Metro's output (both places) |
| `runtime\config\dev-bench.json` | The last `wsm dev bench` result |
| `~/bin/wsmg dev` (Mac) | The Mac helper, from the installed guest payload (`current/src/wsm-guest/dev/wsm-dev.mjs`) |
| `~/.local/share/wsm/dev/<name>.json` (Mac) | The installed dev client: fingerprint, simulator, bundle id, link schemes |
| `~/.local/share/wsm/dev/<name>-build.log` (Mac) | The last build's output |

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| `eas.json has no build profile with "developmentClient": true and "ios": {"simulator": true}` | Add one (above), or pass `--profile`. |
| `WSM's tools aren't installed in the Mac yet` or `... are older than this wsm.exe` | The guest payload: WSM installs or updates it about 30 s after the Mac connects. Manager > Settings > General > WSM tools in macOS shows it and has Update. |
| `wsm dev needs Node.js 22 or newer in the Mac` | Install Node 22+ in the Mac (macbuild's setup brings it), in `~/.local/bin`, Homebrew or `/usr/local/bin`. |
| `macbuild is not installed in the Mac` | Install macbuild there, or build a dev client yourself and install it once; `wsm dev` keeps an installed one. |
| The app shows "Could not connect to development server" | Metro died or is still starting: see the status line and `dev-<name>-metro.log`. With Metro on Windows, check that nothing else has the port. |
| The app gets HTTP 403 from Metro on Windows | An Expo CLI that doesn't let `REACT_NATIVE_PACKAGER_HOSTNAME` through its loopback check (SDK 58 does); try `--metro mac`. |
| A change isn't picked up | The file matches an ignore rule (or `.wsmignore`); see the log for `refused`. |
| Native changes keep rebuilding | Something that changes on every run is in the fingerprint (a generated file under `ios/`); add it to `.fingerprintignore`. |

## What has been tested

- `tests/wsm_dev_loop_tests.cpp`: arguments, ignore rules, change classification, the install plan, the Metro
  choice, the bench parser and percentile maths, the recovery order and backoff, the app's pushed state and the
  reopen backoff, the helper check, wsmd's event stream (SSE parsing, the VM state in it), the status line, the
  protocol's request lines and reply parser. Run by `tests/run-host-model-tests.sh` (Linux) and CMake (Windows).
- `tests/dev/wsm-dev.test.mjs` (`node --test tests/dev/*.test.mjs`): the Mac helper's sync, atomic writes, profile
  and simulator choice, dependency stamps, fingerprints through a fake macbuild and the fallback, the probe with a fake
  `xcrun`, a build through a fake macbuild and following one an earlier session started, the app watch after an open
  (pushed `A` lines, a newer open replacing the watch), the output-triggered ready check, and a whole session over
  pipes. Run by `tests/guest/run-all.sh`.
- `tests/guest/test-wsmg.sh`: `wsmg dev` is in the payload, finds Node, refuses an old Node (exit 4) or none (exit 3),
  and a missing helper (exit 127).
- `tests/wsm_dev_protocol_tests.cpp`: the C++ side's requests and parser against the real helper, started through
  the checkout's `wsmg dev session`.
- Checked live, outside the tests: Expo SDK 58's `--localhost` with `REACT_NATIVE_PACKAGER_HOSTNAME=10.0.2.2`
  (manifest URLs and the `Host` check), Metro's HMR protocol, and the latency numbers above.
- **Not run**: `wsm dev` on Windows, the helper on macOS with real `xcrun simctl` and `caffeinate -w`, a real
  macbuild build, sleep and wake of a real guest. Treat the first real run as a test: watch the log.

## Protocol (for the curious)

`wsm.exe` runs `~/bin/wsmg dev session --name <name>` over one ssh connection and speaks a line protocol on its stdin
and stdout:

| Windows → Mac | Mac → Windows |
|---|---|
| `I <kind> <value>`: an ignore rule (`I clear` resets) | |
| `L <n>` then n lines `<size> <mtime ms> <path>`: the Windows listing | `N <k>` + k paths the Mac needs, `X <m>` + m paths only the Mac has |
| `W <len> <mtime ms> <path>` then len bytes: write a file | |
| `D <path>`: delete | |
| `S <seq>`: everything before this is on disk | `S <seq> <files> <bytes> <ms>` |
| `C <id> <verb> <json>`: a request (`probe`, `fingerprint`, `deps`, `build`, `install`, `open`, `alive`, `prune`, `ping`) | `O <id> <text>` progress lines, then `R <id> <json>` |
| | `E <text>`: an error that isn't an answer (a refused path) |
| | `A running <pid>` / `A stopped`: the app's state after an `open`, pushed when it changes |

Metro in the Mac runs as a second ssh session, `wsmg dev metro`, which prints `PORT`, `READY`, Metro's output as
`M` lines and `EXIT`, and stops Metro's whole process group when its stdin closes (when `wsm.exe` or the ssh
connection goes away).
