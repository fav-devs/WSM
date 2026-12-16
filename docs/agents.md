# AI agents and the Mac

WSM lets an AI agent on Windows use the Mac: run commands and builds, read and write files, open and quit
apps, look at the screen and click and type. Two ways in:

- **MCP**: `wsm mcp` is a [Model Context Protocol](https://modelcontextprotocol.io) server on stdin/stdout.
  Every call is checked against the user's switches and written to the activity log.
- **The command line**: `wsm -- COMMAND`, `wsm ui ...`, `wsm screenshot` and the `--json` power verbs
  ([mac-shell.md](mac-shell.md)), for agents and scripts that run shell commands rather than MCP tools.

Status: the MCP server, the switches and the log are unit-tested on Linux (`tests/wsm_mcp_server_tests.cpp`,
`tests/wsm_agent_policy_tests.cpp`; the tool scripts run through a real `/bin/sh` with a fake `wsmg`). The
Mac side of the UI tools (`wsm_apps ui` in `src/wsm-guest-agent/wsm_apps.m`) is compile-checked against
GNUstep with stub headers and its request/response format is tested in `tests/guest/test_ui.c`. Neither the
Windows plumbing nor the Mac UI code has yet run on a real Windows PC or Mac.

## Connecting an agent

Claude Code:

```
claude mcp add wsm -- "<WSM folder>\wsm.exe" mcp
```

`wsm agent mcp-command` prints that line with the real folder, and the Manager shows it with a Copy
button (Developer > AI agents). Other MCP clients take the same command: program `wsm.exe`, argument `mcp`,
transport stdio.

The server speaks MCP protocol versions 2025-11-25, 2025-06-18, 2025-03-26 and 2024-11-05, and implements
`initialize`, `ping`, `tools/list` and `tools/call`. Tool results carry text (and an image for screenshots),
`structuredContent` with the same data as JSON, and `isError` when a tool failed.

## Tools

| Tool             | Switch         | What it does                                                                 |
|------------------|----------------|------------------------------------------------------------------------------|
| `mac_status`     | (agents on)    | whether macOS is running, its size                                           |
| `mac_power`      | Start and stop | start, wake, rest (sleep) or shut down macOS                                 |
| `mac_run`        | Run commands   | one shell line in a zsh login shell; exit code, stdout, stderr; `cwd`, `stdin`, `timeout_s` (default 120 s, at most 3600) |
| `mac_read_file`  | Read files     | a file as text, or base64 when it is not UTF-8; `offset`, `max_bytes` (default 256 KiB, at most 8 MiB) |
| `mac_list_dir`   | Read files     | the names in a folder, folders ending in `/`                                 |
| `mac_write_file` | Write files    | create, replace or append; missing folders are created                       |
| `mac_apps`       | Open and quit apps | the running apps                                                         |
| `mac_app`        | Open and quit apps | open, activate, hide or quit an app by bundle id or name                 |
| `mac_screenshot` | See and use the screen | a PNG of the screen or of one app's front window, and where it is on screen |
| `mac_ui_tree`    | See and use the screen | the accessibility tree of an app: roles, titles, values, frames, ids |
| `mac_ui_click`   | See and use the screen | press an element by id, or click at a screen point                   |
| `mac_ui_type`    | See and use the screen | type text into the focused field                                     |
| `mac_ui_key`     | See and use the screen | press a key combination (`cmd+s`, `cmd+shift+t`, `return`, `f5`)     |
| `mac_clipboard`  | Use the clipboard | get or set the Mac clipboard's text                                       |
| `mac_snapshots`  | Take snapshots | list snapshots, take a new one (never restore or delete)                     |

Paths may be Mac paths, `~/...`, or Windows paths on a drive shared with the Mac (`C:\src` is
`~/Windows/C/src`). Long command output keeps its beginning and its end with a marker in the middle.

Tools that need macOS wake a resting Mac. They start a shut-down Mac only when **Start and stop** is on;
otherwise they answer that macOS isn't running and the agent can ask the user.

## Switches

The Manager (Developer > AI agents) has one switch per row; `wsm agent status|allow|deny KEY` does the same
from a terminal. They are stored in `runtime\config\agent.json` and read on every call, so a change applies to
the agent's next request without restarting it.

| Key           | Title                    | Default |
|---------------|--------------------------|---------|
| `mcp`         | Agents can use the Mac   | on      |
| `run`         | Run commands             | on      |
| `files_read`  | Read files               | on      |
| `files_write` | Write files              | on      |
| `apps`        | Open and quit apps       | on      |
| `ui`          | See and use the screen   | on      |
| `clipboard`   | Use the clipboard        | on      |
| `power`       | Start and stop the Mac   | off     |
| `snapshots`   | Take snapshots           | off     |

`mcp` turns the whole server off: no tools are listed and every call is refused. A tool whose switch is off is
left out of `tools/list`, and a call to it anyway gets an error result that names the switch, so the agent can
tell the user what to turn on.

What the switches are and are not: they decide what the MCP server will do for an agent. They are not a
sandbox. `Run commands` already lets an agent do anything the Mac user can, and an agent that can run commands
on Windows as the user can also run `wsm -- ...`, edit `agent.json` or call `wsm agent allow`. The command line
is the user's own tool, like `ssh`, and is logged but not gated. To keep an agent away from the Mac entirely,
turn off **Agents can use the Mac** and don't give it a Windows shell.

## Activity log

Every MCP tool call, and every `wsm exec`, `wsm ui`, `wsm sim`, `wsm screenshot` and power verb, adds a line to
`runtime\logs\agent-activity.jsonl`:

```json
{"t":1765370000000,"via":"mcp","tool":"mac_run","summary":"make test","ok":true,"ms":8120,"client":"claude-code"}
```

`via` is `mcp` or `cli`; `client` is the name the MCP client gave in `initialize`. Summaries are cut to 200
characters. Typed text (`mac_ui_type`, `wsm ui type`, `wsm sim type`) is never written, only its length, as it may be a
password. File contents and command output are never written. The file is rotated to `.1` at 1 MiB, so the log
holds at most about 2 MiB.

Read it in the Manager (Developer > What agents did), with `wsm agent log [-n N] [--json]`, or from wsmd at
`GET /api/agent/activity?n=N`.

## UI automation on the Mac

`mac_screenshot`, `mac_ui_*`, `wsm screenshot` and `wsm ui` go to `wsmg ui` on the Mac, which hands the
request to `wsm-agent apps watch` (LaunchAgent `com.wsm.apps`), the helper that runs in the logged-in user's (Aqua) session. Only that process
can see windows and post events; an ssh session cannot. Requests and answers pass as files in WSM's support
folder (`ui/<id>.req`, `ui/<id>.resp`) and expire after 30 seconds.

macOS asks for three privacy grants for `/Users/wsm/bin/wsm-agent`, WSM's one program with permissions: Accessibility (the tree, pressing buttons),
Post Event (clicks and keys) and Screen Recording (screenshots). An unattended install sets them through
`grants.conf` ([unattended-grants.md](unattended-grants.md)); otherwise the user allows them once in System
Settings > Privacy & Security. Without them the tools answer with the grant that is missing; `wsmg grants` re-applies them.

```
wsm screenshot --out mac.png              the whole screen (scaled to at most 1568 px)
wsm screenshot --app com.apple.Safari --json
wsm ui tree --app com.apple.TextEdit --depth 8
wsm ui click --id 0.2.5
wsm ui click --at 640,400 --double
wsm ui type "hello"                       or: echo hello | wsm ui type
wsm ui key cmd+s
```

Screen points are the Mac's (top-left origin), the same in the tree, the screenshot's position and clicks.

`wsmg ui` has more operations, used by `wsm sim`:

- `windows --app B` lists an app's on-screen windows (number, title, bounds, front to back) and the displays
  (bounds, visible area without menu bar and Dock, main, refresh rate).
- `drag [--app B] [--window N] --at X,Y [--at X,Y ...] [--ms N] [--hz N|display] [--ease E] [--retry]` moves the
  pointer to the first point and waits 30 ms, presses, follows the points and releases (one point: press and
  hold). Events go out on a steady clock, 120 a second by default (`--hz`, 10..480, or the display's rate),
  each at the position the ease curve gives for that moment: `linear` (the default here), `in-out`, `out` or
  `fling` (a flick that slows down and lifts while still moving). With `--window`, it first checks that the app
  is active and the window is key and in front at the first point, and reports `"frontmost"`. `--retry` (a tap
  in a window, needs Screen Recording) taps once more when the window drew nothing within 0.7 s.
  `--for MS [--bounce] [--pause MS]` (two or more points, `--ms` per stroke) makes the stroke again and again until
  MS (up to 10000) has passed, `--pause` (0..2000 ms) apart, every other one backwards with `--bounce`, in one
  request; the answer says how many `"strokes"` it made.
- `move --app B --window N --to X,Y` moves a window (Accessibility) and answers its new bounds.
- `fps --app B --window N [--ms N] [--capture auto|sck|display-stream|window-server|window-poll]` counts the window's
  frames for N ms (500..25000, default 5000; needs Screen Recording) and answers `method`, `fps`, `frames`,
  frame-interval `p50_ms`, `p95_ms`, `max_ms`, `display_hz`, `moving_s`, `moving_fps`, and `start_ms`,
  `fallback_from`, `polls`/`poll_hz` when they apply, plus `capture_process` (pid, launchd job, whether it is the
  one in `gui/<uid>`, audit session flags, GUI session, Screen Recording) and `capture_process_text`. Errors name the
  capturing process too; one that is not in the GUI session refuses at once. `auto` tries ScreenCaptureKit (30 s to
  start), then a CGDisplayStream of the window's display, then the window server's picture of the window
  (CGSHWCaptureWindowList, not through replayd), then CGWindowListCreateImage, and skips the first two for 10 min
  after they failed ([ios-simulator.md](ios-simulator.md#wsm-sim-fps)). The agent keeps serving other requests
  while it counts, and creates `<id>.started` in the spool when counting begins.

`--window N` (click, drag, type, key) raises that window of the app first; `type --keycodes` sends ASCII as US key codes.

## The iOS Simulator

`wsm sim` taps, swipes, scrolls and types in the iOS Simulator in device points, takes the device's own
screenshot and measures frames per second on Windows: [ios-simulator.md](ios-simulator.md). It uses the same
helper and grants as `wsm ui`.

## wsmd API

For the Manager, with the API token ([architecture.md](architecture.md#talking-to-wsmd)). A request whose `Origin`
header names another web page is refused (403) as well, reads included:

- `GET /api/agent/settings`: `{ok, policy, permissions:[{key,title,detail,on,default}], mcp_command, wsm_exe, terminal, terminal_off}`
- `POST /api/agent/settings` with `{"run":false, ...}`: known keys and booleans only, all or nothing
- `GET /api/agent/activity?n=50` (1 to 500): `{ok, items:[...]}`, newest first
- `POST /api/agent/terminal` with `{"action":"install"|"remove"}`: the Windows Terminal profile
