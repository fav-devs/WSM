# The Mac's command line from Windows

`wsm.exe` gives macOS a command line in Windows the way `wsl.exe` does for Linux: a shell in any terminal,
one-off commands whose output and exit code come back to Windows, path translation, and verbs to start and
stop the Mac from scripts. AI agents get the same through `wsm mcp` (see [agents.md](agents.md)).
React Native and Expo apps get a hot-reload loop with `wsm dev` (see [wsm-dev.md](wsm-dev.md)).

Status: the pure parts (quoting, paths, `WSMENV`, the remote command line, status parsing, the Terminal
profile) are unit-tested on Linux in `tests/wsm_mac_shell_tests.cpp`. The Windows plumbing
(`src/wsm-runtime/src/agent_cli.cpp`: OpenSSH, pipes, the console) is compile-checked with MinGW only and has
not yet run on Windows against a real Mac.

## Shell

```
wsm                       a macOS login shell, in the Mac folder of the current Windows folder
wsm ~                     the same, in the Mac home folder (also: wsm --home, wsm shell --home)
wsm --cd /usr/local       the same, in that folder (a Mac path, ~/..., or a Windows path on a shared drive)
```

Windows drives are shared with the Mac at `~/Windows/<letter>`, so `C:\src\app` is
`/Users/wsm/Windows/C/src/app` on the Mac. When the current Windows folder is on a drive that is not shared
(or is a UNC path), `wsm` says so and opens the shell in the home folder. An explicit `--cd` that the Mac
cannot reach is an error (exit 1), not a silent fallback.

The shell is the Mac user's own login shell (`$SHELL -l`, zsh by default), so `PATH` has Homebrew and
everything else from `~/.zprofile`.

## One command

```
wsm -- make test                  run a command; its stdout, stderr and exit code are wsm's
wsm exec -c "git status | head"   one shell line
wsm exec --cd C:\src\app -- npm test
wsm exec --no-start -- uptime     fail (exit 3) rather than start the Mac
```

Arguments are quoted for the Mac shell one by one, so `wsm -- echo "a b" '$HOME'` prints `a b $HOME`; use
`-c` when you want the Mac shell to expand something. A terminal (pseudo-tty) is used only when wsm's own
stdin and stdout are a console; force it with `--tty` or turn it off with `--no-tty`. Without a console,
stdin is passed through, so `type data.csv | wsm -- sort` works.

`wsm exec` starts macOS when it is shut down and wakes it when it is resting, then waits (up to 5 minutes)
until commands work. With `--no-start` it exits with 3 instead. While the command runs, `wsm exec` holds a
keep-awake lease, so WSM doesn't pause an idle-looking Mac in the middle of a long command
([wsm-build.md](wsm-build.md#keeping-the-mac-awake)). For Expo builds with MacBuild, see [`wsm build`](wsm-build.md).

### Windows variables: WSMENV

Like `WSLENV`: a `:`-separated list of Windows environment variable names to pass to the Mac command.

| Entry       | Passed as                                                                 |
|-------------|---------------------------------------------------------------------------|
| `NAME`      | the value as it is                                                        |
| `NAME/p`    | one Windows path, translated to the Mac (`C:\x` to `/Users/wsm/Windows/C/x`) |
| `NAME/l`    | a `;`-separated list of Windows paths, translated and joined with `:`     |

Unset names, and names that are not valid shell variable names, are skipped.

```
set WSMENV=GOFLAGS:PROJECT/p
set PROJECT=C:\src\app
wsm -- sh -c 'cd "$PROJECT" && go test ./...'
```

## Paths

```
wsm path C:\src\app               /Users/wsm/Windows/C/src/app
wsm path -w ~/Windows/D/data      D:\data
wsm path -m D:\data               force the direction (-m to the Mac, -w to Windows)
```

Without `-m` or `-w`, a path that starts with `/` or `~` goes to Windows and anything else to the Mac
(relative Windows paths from the current folder). A Mac path outside `~/Windows`, or a Windows path on a
drive that is not shared, has no counterpart: `wsm path` exits 1 for it.

## Starting and stopping

```
wsm status [--json]
wsm start  [--timeout S] [--no-wait] [--json]   start (or wake) macOS and wait until commands work
wsm wake   [--timeout S] [--no-wait] [--json]   wake a resting Mac; does not start a shut-down one
wsm wait   [--timeout S] [--json]               wait for a starting Mac
wsm sleep  [--json]                             rest: pause macOS, keeping it in memory
wsm stop   [--json]                             shut macOS down cleanly
```

`wsm status --json` prints one object:

```json
{"state":"ready","ready":true,"guest_connected":true,"pid":4120,"uptime_ms":930000,
 "vcpus":8,"ram_mb":16384,"working_set_mb":9120,"ssh_port":2222,
 "watchdog":{"level":"warn","summary":"slow: load 31.0 on 8 CPUs; busiest: Simulator 380%, mds_stores 60%","age_s":42,"stale":false}}
```

`watchdog` is the last state the Mac's guest watchdog sent ([guest-watchdog.md](guest-watchdog.md)), or
`null` before it has reported. `level` is `ok`, `warn` or `alert`; `stale` is true when it is more than 30 min
old. The text form shows it as one line, `Mac:   WARN slow: load 31.0 ...` (no prefix when `ok`, and
`(N min old)` when stale). Inside the Mac, `wsmg watchdog status` has the details.

`state` is one of `ready`, `paused`, `stopped`, `starting`, `stopping`, `waiting_for_guest`,
`setup_attention`, `not_installed`. `ready` is true only when commands will work.

### Exit codes

| Code | Meaning                                                                |
|-----:|------------------------------------------------------------------------|
| 0    | done                                                                   |
| 1    | failed (the message says why)                                          |
| 2    | wrong usage                                                            |
| 3    | macOS isn't running (and wsm was told not to start it)                 |
| 5    | WSM's background service (wsmd) isn't running                          |
| 124  | timed out                                                              |
| 255  | no connection to macOS                                                 |

`wsm exec` and `wsm -- ...` return the Mac command's own exit code once it ran; 1, 3, 5 and 124 when macOS
could not be made ready, and 255 when ssh could not connect. Code 4 is reserved for "refused" and not used by
the command line today.

## Windows Terminal

WSM adds a **macOS** profile to Windows Terminal, like a WSL distribution's, as a
[JSON fragment](https://learn.microsoft.com/windows/terminal/json-fragment-extensions) at
`%LOCALAPPDATA%\Microsoft\Windows Terminal\Fragments\WSM\wsm.json`. Its command line is
`"<install folder>\wsm.exe" shell --home`. wsmd writes it when it starts, unless the user removed it.

```
wsm terminal status          installed, out of date (wsm.exe moved) or not installed; exit 0 only when installed
wsm terminal install
wsm terminal remove          also stops wsmd from adding it again
```

The Manager has the same button (Developer > Terminal).

## How it connects

OpenSSH (`ssh.exe`, built into Windows 10 and 11) to `wsm@127.0.0.1` on the runtime's forwarded port (2222
by default), with WSM's own key (`runtime\config\guest\id_ed25519`) and its own known-hosts file
(`runtime\config\guest\known_hosts`). The user's `~/.ssh/config` and keys are never read or changed. After
macOS is reinstalled its host key changes; `wsm ssh-forget` drops the old one.

## Logging

`wsm exec`, `wsm ui`, `wsm sim` ([ios-simulator.md](ios-simulator.md)) and `wsm screenshot` add a line to the agent activity log (see
[agents.md](agents.md)), because that is how a script or an agent without MCP drives the Mac. They are not
gated by the agent switches: the command line is the user's own tool, like ssh. An interactive `wsm` shell is
not logged.
