# Guest watchdog (`wsm-agent watchdog`)

A mode of `wsm-agent` in the macOS guest that answers two questions: "what just crashed?" and "why is my Mac
slow?". It watches crash and panic reports, launchd crash loops, the load average and processes that
keep a CPU busy. Each finding is written to a local history file and, rate limited, posted as a Windows
notification through the usual `N` line (see [guest-notifications.md](guest-notifications.md)). Its
current state is sent to the host as a `G` line, so `wsm status` and `/api/vm/status` can show it.

It ships in the guest payload ([guest-bundle.md](guest-bundle.md)) and is **on by default**: the
`watchdog` agent, LaunchAgent `com.wsm.watchdog`, which runs `~/bin/wsm-agent watchdog run`. It is not a
binary of its own: it is a mode of the one signed `wsm-agent` (`com.wsm.agent`), with its permissions, like
`notify`, `apps` and `winbus`. `~/bin/wsm-watchdog` is a forwarding shim (`exec wsm-agent watchdog "$@"`)
for scripts written before.

## Why

On a real macOS 26 guest under QEMU/WHPX:

- `bluetoothd` exits with code 1 (no Bluetooth controller) and launchd restarts it about every 30 s.
  Twice this ended in a kernel panic in `pmap_page_protect` (from bluetoothd's `vm_fault`), once 53 minutes
  into a build. Nothing on the Windows side said so.
- The simulator pushes the load to about 400 on its first boot, with no clue which process it was.
- A crash can end a long build without a word.

In Windows, each change of its level or summary is also a line in WSM's `logs\\mac-watchdog.log`, which the
diagnostics export includes.

## What it detects

| Kind | Source | Notification |
|---|---|---|
| `panic` | new `*.panic` in `/Library/Logs/DiagnosticReports` (JSON header + `panicString`, and the old text form) | "macOS restarted after a kernel panic": the cause line, the process, a hint. Always sent (no per-key gap); rate limited only by the hourly cap |
| `crash` | new `*.ips` with `bug_type` 309 / 109, or a legacy `*.crash`, in either DiagnosticReports folder | "<process> crashed on the Mac": exception type + signal (`EXC_BAD_ACCESS (SIGSEGV)`), the crashing frame or `asi` message when there is one. At most once per process per hour |
| `jetsam` | `JetsamEvent-*.ips` (`bug_type` 298) | "macOS ran out of memory" with the largest process |
| `crash_loop` | launchd `runs` counters (`launchctl print`) | "<label> keeps crashing on the Mac": restarts in the window, last exit code, a suggested action. Once per job per day |
| `load` / `load_ok` | `getloadavg` | "The Mac is slow: load N on M CPUs": the top processes by CPU, with hints. `load_ok` (back to normal) is history only |
| `runaway` | `ps` CPU time between samples | "<process> is using a full CPU on the Mac": percent and minutes. Once per process (pid) |
| `start` | the daemon starts | history only |

Other report types (`cpu_resource`, `wakeups_resource`, hang reports, ...) are ignored.

### Panics

The cause is the first line of the panic string, cleaned up:

- `panic(cpu 2 caller 0xffffff80...): "pmap_page_protect: ..." @pmap.c:2181` becomes
  `pmap_page_protect: ... (pmap.c:2181)`;
- `Kernel trap at ..., type 14=page fault, registers:` loses `, registers:`;
- the first kernel frame that is not a panic helper (`panic*`, `Debugger*`, `kdp_*`, `*_trap`, ...) is
  appended: `... in pmap_page_protect_options`.

The process comes from `Panicked task ...: pid N: NAME` or `process name corresponding to current thread`.

Panic reports are readable by admin users only. The guest user is an admin, so the agent can read them.
A report the watchdog cannot read yet (still being written, or not readable) is retried for 120 s and then
skipped, with the reason in `/tmp/wsm-watchdog.log`.

### Crash loops

Every `loop_scan_s` (60 s) the watchdog reads `launchctl print system` and `launchctl print gui/<uid>`.
Services with a non-zero last exit status (or already tracked) are candidates; for each, `launchctl print
<domain>/<label>` gives `runs = N`. When `runs` grows by `loop_runs` (5) or more within `loop_window_s`
(600 s), the job is in a crash loop. It is reported **once**; a job that stays stable for the window is
forgotten, and may be reported again (after the one-day gap) if it starts looping again. Jobs that are
stable are looked at less often (back off from 60 s to 15 min), and at most 16 `launchctl print` calls run
per scan.

**What WSM turns off on purpose is not reported.** `wsm-trim.sh` disables jobs (bluetoothd without a
Bluetooth controller, the notification job when notifications are off, Spotlight with SIP off, its lists of
background jobs) and freezes processes with SIGSTOP (corespotlightd and spotlightknowledged with SIP on). At
every connect it writes them to `<support>/watchdog/wsm-quiet`:

```
# Written by wsm-trim.sh ... Rewritten each time.
job com.apple.bluetoothd
proc corespotlightd
```

When a loop starts, the watchdog checks that list (re-read when it changes) and then
`launchctl print-disabled` (`system`, or `gui/<uid>` and `user/<uid>`): a job that is listed or disabled
(by WSM or by the user) is logged as `not reported` and left out of the state. These calls run only when a
loop starts, not on every scan. A `proc` in the list is never a runaway, and its crash reports go to the
history without a notification.

The `system` domain is read without root. If a macOS version refuses that, `gui/<uid>` still works and
`/tmp/wsm-watchdog.log` says `launchctl print system did not run`; panics and crashes do not depend on it.

### Load and runaway processes

The load is high when the 1-minute average is above `load_factor` x CPUs (2.0 x) for `load_sustain_s`
(120 s). It is normal again below 70 % of that (hysteresis). The notification lists the top processes by
CPU, measured from two `ps -Ao pid=,time=,comm=` samples.

`ps` runs every 120 s, every 30 s while the load is above half the threshold. A process is a runaway when
it uses `runaway_pct` (90 %) of a CPU or more for `runaway_s` (600 s). Each process is reported once.

### Hints

A finding carries a one-line suggested action where WSM knows one:

| Match | Hint |
|---|---|
| `bluetoothd` (crash loop, or a panic in `pmap_page_protect` / with bluetoothd as the process) | `sudo launchctl disable system/com.apple.bluetoothd`, then restart macOS |
| out of memory (`jetsam`) | give the Mac more memory, or close apps |
| Simulator / CoreSimulator / launchd_sim / Sim* | the first boot of a simulator device builds caches and settles in minutes; `wsmg sim-tune` |
| Spotlight (`mds`, `mds_stores`, `mdworker`, `corespotlightd`) | indexing settles when done; leave folders out in Search Privacy (not for panics) |
| build tools (`clang`, `swift-frontend`, `ld`, `xcodebuild`, ...) | load: "A build is running."; crash: the build failed, run it again |
| `kernel_task` | macOS is short of memory or too hot; `wsmg memory status` |
| any other crash loop | `log show --last 10m --predicate 'process == "<name>"'`, and `[sudo ]launchctl disable <domain>/<label>` if the VM does not need it |

## Cost when idle

No polling for reports. On macOS the run loop is one `kqueue`:

- `EVFILT_VNODE` (`O_EVTONLY`) on `~/Library/Logs/DiagnosticReports` and `/Library/Logs/DiagnosticReports`.
  A change starts a scan 3 s later (debounce); a report younger than 2 s is left for a retry 10 s later.
- `EVFILT_TIMER` every 30 s (`NOTE_BACKGROUND`, so the kernel may coalesce it): `getloadavg`, and the
  crash-loop and `ps` work when they are due.
- `EVFILT_SIGNAL` for TERM, INT, HUP.
- A full report scan every 10 min as a safety net.

The LaunchAgent runs it as `ProcessType Background`, `Nice 10`, `LowPriorityIO`. Between timer ticks it
sleeps in `kevent`.

## Rate limits

Every notification has a key (`panic:<file>`, `crash:<process>`, `loop:<label>`, `load`,
`runaway:<name>`, `jetsam`):

- per key, at most one notification per `notify_gap_s` (1 hour); crash loops once per day; panics have no
  per-key gap (each panic is its own report);
- in total, at most `notify_per_hour` (6) notifications per hour;
- what was held back is still written to the history (`"notified":false`), and the next notification ends
  with "(N more alerts held back: wsmg watchdog history)".

The limits survive restarts (`<support>/watchdog/rate`). The reports already seen are kept as a
watermark (newest mtime plus the names at that time, `<support>/watchdog/seen`); on the first run, reports
older than the last boot are not announced.

## Files

`<support>` is `~/Library/Application Support/WSM`.

| Path | |
|---|---|
| `<support>/watchdog/watchdog.conf` | settings (`key = value`, `#` comments); reloaded when it changes |
| `<support>/watchdog/state.json` | the latest state (what `status` reads) |
| `<support>/watchdog/history.jsonl` | append-only, one event per line; moved to `history.1.jsonl` beyond `history_max_kb` |
| `<support>/watchdog/seen`, `rate` | the report watermark and the rate limiter |
| `<support>/watchdog/wsm-quiet` | written by `wsm-trim.sh`: the jobs and processes WSM turns off on purpose (above) |
| `/tmp/wsm-watchdog.log` | the daemon's log (stderr) |

A history line:

```json
{"t":1797243302,"time":"2026-12-14T10:15:02Z","kind":"panic","process":"bluetoothd","cause":"Kernel trap at 0xffffff8013b1e2a7, type 14=page fault in pmap_page_protect_options","hint":"The VM has no Bluetooth controller, ...","file":"panic-full-2026-12-14-101502.0002.panic","notified":true}
```

Crash loops add `"label"`, `"domain"`, `"runs"`, `"window_s"`, `"exit"`; load events add `"load1"`, `"ncpu"`
and `"top":[{"name","pid","pct"}]`; runaways add `"pid"`, `"pct"`, `"secs"`.

## Commands

`wsmg watchdog ...` runs `~/bin/wsm-agent watchdog ...` (also `wsmg agent watchdog ...`). A `wsm-agent`
from before the watchdog has no such mode: `wsmg` then says to reinstall the payload
(`wsmg install --rebuild`) and exits 127. `wsm-agent modes` lists the modes.

| Command | |
|---|---|
| `wsmg watchdog [status]` | the current summary, whether the daemon runs, the last panic and the recent events. Exit 3 when there is no state yet |
| `wsmg watchdog status --json` | `state.json` plus `"running"` and `"age_s"` |
| `wsmg watchdog history [-n N] [--json]` | the last N events (default 20), as text or JSONL |
| `wsmg watchdog top [SECONDS]` | CPU per process over SECONDS (default 2, at most 60), with hints |
| `wsmg watchdog scan FILE...` | parse reports and print what the watchdog would say (no notification, no history) |
| `wsmg watchdog config` / `set KEY VALUE` | show or change settings |
| `wsmg watchdog test-notify` | send a test notification to Windows |
| `wsmg watchdog on` / `off` | the same as `wsmg agents enable/disable watchdog` (also the `watchdog` switch in `wsmg settings` and the WSM menu) |
| `wsmg watchdog log [N]` | the last N lines of `/tmp/wsm-watchdog.log` |

`wsmg doctor` has a `watchdog` check: `ok` with the summary when `state.json` is less than 15 min old,
`warn` when the agent is enabled but not reporting.

Example (after the panic fixture was dropped into the watched folder):

```
$ wsmg watchdog
WSM Watchdog: alert - kernel panic just now: Kernel trap at 0xffffff8013b1e2a7, type 14=page fault in pmap_page_protect_options (bluetoothd)
load:        0.08 0.33 0.23 on 4 CPUs (high above 8.0)
busiest:     nothing above 1% CPU at the last sample
last event:  2026-12-15T16:22:59Z panic bluetoothd: Kernel trap at 0xffffff8013b1e2a7, type 14=page fault in pmap_page_protect_options
             -> The VM has no Bluetooth controller, so bluetoothd exits and launchd restarts it every few seconds; ... Turn it off: sudo launchctl disable system/com.apple.bluetoothd, then restart macOS.
last panic:  (the same)
since start: 1 panic(s), 0 crash(es), 0 crash loop(s)
updated:     11 s ago, running
```

## Settings

| Key | Default | |
|---|---|---|
| `enabled` | on | off: the daemon stays loaded but does nothing (status says "watchdog is off") |
| `notify` | off | on: Windows notifications (opt-in). The history and status are always kept |
| `notify_crashes` | on | off: app crashes go to the history only (panics, jetsam, loops, load still notify) |
| `loop_runs` | 5 | restarts within the window that make a crash loop |
| `loop_window_s` | 600 | |
| `loop_scan_s` | 60 | how often launchd is read |
| `load_factor` | 2.0 | high load = load1 above this x CPUs |
| `load_sustain_s` | 120 | for this long |
| `runaway_pct` | 90 | percent of one CPU |
| `runaway_s` | 600 | for this long |
| `notify_gap_s` | 3600 | per key |
| `notify_per_hour` | 6 | in total (0 = no notifications) |
| `history_max_kb` | 1024 | before rotation |

## What Windows sees

- **Notifications**: `N` lines with `bundle` `com.wsm.watchdog`, app "WSM Watchdog".
- **State**: a `G <base64(json)>` line, `{"v":1,"level":"ok|warn|alert","summary","updated","load1","ncpu"}`,
  sent when the level changes, when the summary changes (at most every 2 min), and every 10 min as a
  heartbeat. It is a snapshot kind (only the newest waits) and lives 30 min
  ([guest-host-protocol.md](guest-host-protocol.md)).
- The summary is the most important current fact: a crash loop, then a panic in the last 24 h, then high
  load (with the top process), a runaway, a crash or jetsam in the last hour, else `ok`.
- `wsmd` keeps the last `G` (across reconnects) and adds it to `GET /api/vm/status` as
  `"watchdog":{"level","summary","age_ms","stale"}` (`null` before the first one; `stale` after 30 min).
  `wsm status` prints it as a `Mac:` line, and `wsm status --json` has
  `"watchdog":{"level","summary","age_s","stale"}` ([mac-shell.md](mac-shell.md)).

The Manager does not show it yet; it reads the same `/api/vm/status`.

## Code and tests

| Path | |
|---|---|
| `src/wsm-guest-agent/watchdog/wsm_watchdog_core.{c,h}` | pure detection logic: report parsing, hints, launchctl and ps parsing, crash-loop, load and runaway trackers, rate limiter, JSON |
| `src/wsm-guest-agent/watchdog/wsm_watchdog_engine.{c,h}` | files, history, outbox, one scan/tick; launchctl/ps/loadavg come through an ops table |
| `src/wsm-guest-agent/watchdog/wsm_watchdog_main.c` | `watchdog_main`, the `wsm-agent watchdog` mode: CLI, the kqueue loop (a plain timer loop on other systems, for tests). Built into `wsm-agent` by `build-all.sh`; with `-DWSM_WATCHDOG_STANDALONE` it has its own `main` (tests only) |
| `src/wsm-guest/agent/wsm-trim.sh` | writes `wsm-quiet` |
| `src/wsm-guest-agent/watchdog/com.wsm.watchdog.plist` | the LaunchAgent template |
| `src/wsm-runtime/include/wsm/watchdog_model.hpp` | host: validates `G` lines, keeps the last state |
| `tests/fixtures/watchdog/` | panic, crash, jetsam reports; `launchctl print` and `ps` output |
| `tests/guest/test_watchdog.c` | unit tests on the fixtures, and the engine end to end with fake launchctl/ps/load |
| `tests/guest/test-watchdog.sh` | the CLI and the run loop (Linux timer mode) |
| `tests/guest/test-trim-quiet.sh` | `wsm-trim.sh`'s `wsm-quiet` (SIP on and off, with and without a controller) |

Run: `sh tests/guest/run-all.sh` (guest) and `sh tests/run-host-model-tests.sh` (host).

### Not verified on a Mac yet

The tests run on Linux. To check on the guest:

- the kqueue loop and its idle cost (`top -pid $(pgrep -f 'wsm-agent watchdog run')`, should stay at 0.0 %);
- `launchctl print-disabled system` as the user (the quiet check reads it);
- `launchctl print system` as the user on macOS 26 (crash loops of system daemons depend on it);
- that panic reports in `/Library/Logs/DiagnosticReports` are readable by the guest user;
- the exact report formats of macOS 26: the fixtures follow the documented `.panic` / `.ips` formats.
  `wsmg watchdog scan /Library/Logs/DiagnosticReports/*.panic` shows how a real report is read.
