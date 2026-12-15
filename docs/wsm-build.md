# `wsm build`: Expo builds in the Mac, timed and diagnosed

`wsm build` runs a [MacBuild](https://github.com/fav-devs/macbuild) build (`eas build --local`) in the Mac from a
Windows terminal. While it runs it prints one line per stage, with the stage's time and the change against the
previous build of the same project. At the end it prints a table and the diagnostics, and writes it all to a JSON report.

```
wsm build notes                                   MacBuild's default profile (development), fast mode
wsm build notes --profile preview --install       then install it (MacBuild's --install)
wsm build notes --no-fast                         without the Xcode compile cache
wsm build notes --output C:\builds\notes.tar.gz   a Windows path on a drive shared with the Mac is fine
wsm build notes --json C:\builds\notes.json       also write the report here
wsm build notes -- --platform android             anything after -- goes to macbuild as is
wsm build history [notes] [-n 20] [--json]        earlier builds, newest first
```

MacBuild has to be installed in the Mac at `~/.macbuild` (or pass `--macbuild PATH`), and the project listed in its
`projects.conf`. `wsm build` starts macOS if it is shut down (`--no-start` to fail instead, exit 3) and wakes it if it
is resting.

## What it prints

```
wsm build notes (development): macOS x86_64, 8 CPUs, load 0.42
  Xcode cache on, CAS 2.1 GB; adaptive memory active; kept awake
  comparing with 20261213170000-notes (24m 19s)
  build 20261214180000-notes
  log   /Users/wsm/.local/share/macbuild/builds/20261214180000-notes/build.log
  [  1:17] pre-EAS                     1m 17s  +3s (last 1m 14s)
  [  1:19] SETUP_WORKINGDIR                2s  ±0s (last 2s)
  ...
  [  6:49] INSTALL_PODS                3m 10s  +10s (last 3m 00s)
  [ 10:01] EAGER_BUNDLE                3m 10s  ±0s (last 3m 10s)
  ... RUN_FASTLANE 6m 12s (last 13m 55s)  total 16m 13s  load 7.9      (a status line, on a console only)
  [ 23:21] RUN_FASTLANE               13m 20s  -35s (last 13m 55s)
  [ 23:27] PREPARE_ARTIFACTS               6s  ±0s (last 6s)
  > built: /Users/wsm/Desktop/notes-development.tar.gz (41M) in 23 min
```

The first column is the time since the build started. Lines starting with `>` are MacBuild's own output. The table
at the end has every stage, then the stages grouped:

| group | what it is |
|---|---|
| `pre-eas` | MacBuild before EAS's first phase: fingerprint, the build lock, the work directory |
| `pods` | `INSTALL_PODS` |
| `bundle` | `EAGER_BUNDLE`, the JavaScript bundle EAS builds before Xcode |
| `xcode` | `RUN_FASTLANE`: fastlane and xcodebuild |
| `gradle` | `RUN_GRADLEW` (Android) |
| `eas-other` | every other EAS phase |
| `after-eas` | after eas exits: moving the artifact, `--install` |

For the test app, a warm build measured about 24 minutes: pre-EAS 77 s, pods about 190 s, bundle about 190 s and Xcode
about 800 s.

**Where the times come from.** EAS prints a `[PHASE]` marker on its log lines, and MacBuild's `eas_pty.py` adds a
`[PHASE] <time>` line the first time it sees each phase. `wsm build` reads the log as it grows and uses the moment
each phase's first line appears (in the Mac's clock, so it can be compared with MacBuild's `startedAt`). For past
builds it uses those stamps, the dashboard's `meta.json` `phases`, and MacBuild's own "phase times" summary for the
last phase.

Xcode has no time markers of its own inside `RUN_FASTLANE`: xcodebuild prints a task's output only when the task is
done. So without `EAGER_BUNDLE` (older Expo SDKs), the bundle is part of the `xcode` time and is not split out.

**The previous build** is the newest successful build of the same project and profile, from this tool's reports and
from MacBuild's history in the Mac, which includes builds started from the dashboard or a Mac terminal.

## Diagnostics

| key | what is checked |
|---|---|
| `cache` | Whether the Xcode compile cache is on: `--fast`, plus `COMPILATION_CACHE_ENABLE_CACHING = YES` in MacBuild's `lib/fast.xcconfig`, plus no `=NO` on the xcodebuild line. Also the CAS size (`~/.cache/macbuild/xcode-cache`) before and after the build. A CAS that is created is a cold build. A CAS that grew by more than a quarter (and over 256 MB) means mostly misses. If Xcode printed compile-job cache remarks, the hit rate is shown too. |
| `arch` | The guest's architecture. On an Intel (`x86_64`) guest, it warns when arm64 simulator code is compiled: an `arm64` folder under `*-iphonesimulator/…/Objects-normal` in the build's intermediates, or an `arm64-apple-ios…-simulator` triple in the log. That slice can't run here and about doubles Xcode's time. If the build targets `generic/platform=iOS Simulator` with no `ARCHS`/`ONLY_ACTIVE_ARCH`/`EXCLUDED_ARCHS` override, it warns that arm64 may be built. Device builds are arm64 by nature, so they are only noted. |
| `memory` | Whether adaptive memory was held off for the build. If wsmd's `GET /api/vm/busy` has a `memory_hold` field, that answers it. Otherwise the guest's `memory.json` (`wsm-memd`) is sampled every 10 s: if it shrank macOS during the build, there was no hold. Peak use, lowest allowance and memory pressure are shown too. |
| `load` | The guest's 1-minute load average, sampled every 10 s: mean and peak against the CPU count. It warns above 1.5 × CPUs. |
| `panic` | New `*.panic` reports in `/Library/Logs/DiagnosticReports` (and `Retired`), or a changed `kern.boottime`: macOS restarted during the build. |
| `plugin` | A stale local build plugin: `EAS_LOCAL_BUILD_PLUGIN_PATH` is set (in `~/.config/macbuild/env`, the login shell or `~/.zshrc`) and its `eas-cli-local-build-plugin` version differs from the `PLUGIN_PACKAGE_VERSION` that the installed eas-cli asks for. |
| `awake` | Whether wsmd took the keep-awake lease (below). |

Levels: `ok`, `info`, `warn`, `error`.

## Keeping the Mac awake

wsmd pauses macOS after 3 minutes with no app window open and nothing sent to it. A build over ssh is invisible to
that rule, so a 24-minute build would be frozen 3 minutes in. `wsm build` and `wsm exec` hold a **keep-awake lease**
while they run:

```
POST /api/vm/busy  {"id":"build-4242","reason":"wsm build notes","ttl_s":120}    take or renew
POST /api/vm/busy  {"id":"build-4242","ttl_s":0}                                  release
GET  /api/vm/busy  {"busy":true,"leases":[{"id":"build-4242","reason":"wsm build notes","age_s":61,"expires_in_s":59}]}
```

The lease is renewed every 30 s for 2 minutes. A `wsm` that crashes stops renewing, and the Mac goes back to its
normal idle rule within 2 minutes. A lease lasts at most 30 minutes per renewal, and there are at most 32 leases.
While any lease is live, the idle pause (and the idle-time disk compaction) doesn't happen
(`src/wsm-runtime/include/wsm/busy_leases.hpp`).

## Ctrl+C, lost connections

- **Ctrl+C** cancels the build in the Mac: MacBuild gets SIGINT, stops eas, and records the build as cancelled
  (exit 130).
- **Ctrl+C twice** leaves the build running in the Mac and exits. The lease is left for 30 minutes so the build isn't
  paused. Use `wsm build history PROJECT` later.
- **A lost connection** doesn't stop the build. MacBuild runs in its own session in the Mac. `wsm build` waits for
  macOS (up to 15 minutes, for example after a restart) and attaches again, skipping the log lines it already read. It
  tries up to 5 times. If macOS restarted, the build is gone, and the `panic` diagnostic says why.

## The report

Each build is saved to `%WSM_ROOT%\runtime\builds\<id>.json`, plus the `--json` file if one was given.
`wsm build history` reads these reports together with MacBuild's history in the Mac. Builds run by `wsm build` are
marked `*`.

```json
{"schema":"wsm-build/1","id":"20261214180000-notes","project":"notes","profile":"development","platform":"ios",
 "status":"success","started_ms":1765735200000,"finished_ms":1765736640000,"total_ms":1440000,
 "artifact":"/Users/wsm/Desktop/notes-development.tar.gz (41M) in 23 min","failure":"",
 "stages":[{"name":"pre-EAS","group":"pre-eas","ms":77000,"previous_ms":74000,"delta_ms":3000}, ...],
 "groups":{"pre-eas":77000,"pods":190000,"bundle":190000,"xcode":800000,"eas-other":150000,"after-eas":33000},
 "previous":{"id":"20261213170000-notes","total_ms":1459000},
 "diagnostics":[{"level":"warn","key":"arch","text":"compiling arm64 simulator code on an Intel (x86_64) guest: ..."}],
 "wsm":{"exit_code":0,"log":"...","lease":1,"memory_hold":-1,"load_avg":7.2,"load_max":11.0,"samples":142,
        "guest_arch":"x86_64","ncpu":8,"cas_kb_before":2202010,"cas_kb_after":2300314}}
```

`status` is `success`, `failed`, `cancelled`, or `lost` (the connection could not be recovered). The exit code is
MacBuild's, or 255 when the build was lost.

## How it works

| piece | where |
|---|---|
| parsing, stage times, deltas, diagnostics, table, report | `src/wsm-runtime/include/wsm/mac_build.hpp` (pure, tested) |
| the helper that runs in macOS | `src/wsm-runtime/include/wsm/mac_build_driver.hpp` (Python, sent on ssh's stdin) |
| the verb: ssh, live output, Ctrl+C, reattach, files | `src/wsm-runtime/src/agent_cli.cpp` (`cmd_build`) |
| keep-awake leases | `src/wsm-runtime/include/wsm/busy_leases.hpp`, `wsmd.cpp` (`/api/vm/busy`, the idle rule) |
| tests | `tests/wsm_mac_build_tests.cpp` on `tests/fixtures/mac_build`, `tests/wsm_busy_leases_tests.cpp` |

The helper runs as `/usr/bin/python3 -` through the user's login shell. MacBuild needs that Python itself
(`lib/eas_pty.py`), and the login shell gives it the same `PATH` and variables as a terminal build. The helper
starts `macbuild` in a new session, finds its build folder by the `pid` in `meta.json`, and follows `build.log` and
MacBuild's output. Each line is stamped with the Mac's time, along with heartbeats (load, `memory.json`) and the
architectures found in the build's intermediates. Every decision is made on Windows from those lines.
`tests/wsm_mac_build_tests.cpp` runs the helper end to end against a fake MacBuild where `python3` is available
(Linux and macOS): probe, history, a build, attaching again, and cancelling.

Not yet tested against a real Windows PC with a Mac guest: the Win32 part (`cmd_build`) is checked by a MinGW compile
only.
