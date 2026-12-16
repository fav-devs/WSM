# Guest <-> host line protocol (notifications, URL handoff, running apps, Companion)

Status: both sides are written. The guest side is on `feature/guest-automation`
(`src/wsm-guest-agent/wsm_bridge.c`, `common/wsm_outbox.c`, `common/wsm_hostcmd.c`) and unit-tested on
Linux. The Windows side came from `feature/notify-links-misc`, merged into `feature/all`
(`WindowStreamer::send_guest_command`, the watch loop, `notify_service.cpp`, `link_rules.hpp`).
Neither has run against a macOS guest yet.

Since `feature/guest-multicall` the same channel also carries the running Mac apps (`A`), the frontmost
app's menu bar (`M`), the Windows snapshot for WSM Companion (`W`, host -> guest) and the Companion's
launch requests (`L`). All of them are in the tables below. Details are in
[mac-apps-mirroring.md](mac-apps-mirroring.md) and [companion.md](companion.md).

## Where the lines travel

The transport is the one the Windows side chose; this document follows it.

- **Guest -> host:** `N`/`U` lines appear on the stdout of the JXA window reporter (`kWindowScript` in
  `window_streamer.cpp`, run as `ssh ... osascript -l JavaScript -`). The host's watch loop parses
  them next to `S`/`W`/`K`/`A`/`C`.
- **Host -> guest:** `send_guest_command(line)` appends the line over the host's ssh shell:
  `printf '%s\n' '<line>' >> ~/Library/Caches/WSM/host-commands`. Only `[A-Za-z0-9+/=_.\- ]` is sent, at
  most 4096 bytes by default. `send_guest_command(line, max_len)` raises the limit up to 61440 for `W`
  (`companion::kMaxWLine`).

The notification tap and the link router are separate processes that run whether or not a host is
connected, so neither writes to a channel. They queue lines in a spool. `wsm-guest-agent pump` connects
the spool and the command file to the reporter:

```
wsm_notify (LaunchAgent) ─┐
WSM Link Router.app ──────┼─> ~/Library/Application Support/WSM/outbox/*.line ─┐
wsm-guest-agent emit-url ─┘                                                    │
                                                                               ▼
host send_guest_command ──> ~/Library/Caches/WSM/host-commands ──> wsm-guest-agent pump
                                                                               │ stdout: N / U lines
host watch loop <── reporter stdout <── kWindowScript (runs pump, passes on N/U) ┘
```

### pump (what the reporter runs)

`kWindowScript` runs `~/bin/wsm-guest-agent pump` (else `/usr/local/bin/wsm-guest-agent`) with
`NSTask`. It runs about once a second while `outbox/` holds `*.line` files or the size of
`host-commands` changed, and every 10 s otherwise. The reporter prints only lines that match
`^[NUAMLBDP] [A-Za-z0-9+/=]{4,}$`. If the agent is not installed, the reporter behaves as it did before.

**`A` is shared.** The reporter's own Setup Assistant flag is `A 0` / `A 1`, three characters long. The
running-apps snapshot is `A <base64>`, at least six characters long. The watch loop keeps parsing `A 0` /
`A 1` as before and passes an `A` line longer than 5 characters to `on_guest_event`.

One `pump` run:

1. touches `<support>/host-seen`: a host is listening, so links clicked in the Mac go to Windows;
2. re-queues notifications sent 30 s or more ago that have no `NOTIFY_ACK`;
3. runs the new lines of `host-commands` (below). `NOTIFY_ACK` runs inline. `OPENURL` runs in a
   detached child (new session, stdin/stdout on `/dev/null`), so the reporter never waits for an app
   to start;
4. prints every pending, unexpired `N`/`U`/`A`/`M`/`L` line and exits.

The running-apps commands (`ACTIVATE`, `QUIT`, `HIDE`, `APPS_SYNC`) are not run by `pump`, because an
ssh child cannot activate apps or use the Accessibility grant. `pump` spools them to
`<support>/apps-cmd/`, and `wsm_apps watch` (LaunchAgent `com.wsm.apps`, in the Aqua session) runs them.
If that agent has not been alive for 15 s, `ACTIVATE` falls back to a detached `open -g -b <bundle>`.

### Reading host-commands (`common/wsm_hostcmd.c`)

- The read position (device, inode, offset) is kept in `<support>/host-commands.state`, under a
  non-blocking `flock`. When another `pump` or `bridge` holds the lock, the poll is skipped, never
  waited for.
- If the file was truncated, or replaced by a new inode, reading starts again at 0. An unfinished last
  line waits for its newline. A line longer than 64 KiB is dropped whole, including a tail that arrives
  later. `\r\n` is accepted, and empty lines and lines containing NUL are skipped. At most 1 MiB is
  read per poll.
- **Rotation is done by the guest; the host only appends.** Once the file has been read to the end and
  is 64 KiB or more, it is renamed to `host-commands.old`. The host's next `>>` creates a new file. A
  line appended to the old file during the rename is read on the next poll, from the saved offset,
  and then `.old` is deleted.
- On the very first poll (no state file yet), a `host-commands` file not written for two minutes is
  skipped to its end. Caches survive a reboot, and yesterday's `OPENURL` must not open now.
- Each command runs once. There is no reply channel: `PING`/`PONG` exist only on the bridge's stdin.

### Other ways in (testing, other hosts)

```
wsm-guest-agent bridge            # long-lived: stdout = N/U lines, stdin = commands (+ PING/PONG),
                                  # also polls host-commands; exits when stdin closes
wsm-guest-agent drain             # print every pending line, exit
wsm-guest-agent cmd NOTIFY_ACK <id>
wsm-guest-agent cmd OPENURL <b64>
```

The host does not use these today. They run the same code as `pump`.

## Guest -> host

| Line | Meaning |
|------|---------|
| `N <base64(json)>` | A Mac notification. JSON object, UTF-8: `{"id","bundle","app","title","subtitle","body","time_iso","icon_png_b64"?}` |
| `U <base64(url)>` | Open this URL on Windows (`ShellExecuteW`, after the host's own scheme allow-list). |
| `A <base64(json)>` | The running Mac apps: `{"v":1,"apps":[{"bundle","name","pid","policy","hidden","active","windows","badge","icon","path"}]}`. Sent on change only, and again every 5 min. [mac-apps-mirroring.md](mac-apps-mirroring.md) |
| `M <base64(json)>` | The frontmost app's menu bar (Accessibility), or only its name without the grant. [mac-apps-mirroring.md](mac-apps-mirroring.md) |
| `L <base64(json)>` | WSM Companion asks Windows to open something: `{"v":1,"kind":"app\|window\|file\|folder\|url","target"}`. The host's allowlist decides. [companion.md](companion.md) |
| `B <base64(json)>` | A clipboard image or rich text offer: `{"v":1,"id","items":[{"type":"txt\|html\|rtf\|png\|dib","bytes"}]}`. The host copies `~/Library/Caches/WSM/clip/<id>.<type>`. Lives 30 s; only the newest waits. [clipboard.md](clipboard.md) |
| `D <base64(json)>` | Files being dragged on the Mac: `{"v":1,"id","files":[{"path","bytes","dir"}]}` (up to 64, absolute NFC paths). The host takes the drag over when the pointer leaves the Mac window. Lives 30 s; only the newest waits. [drag-out.md](drag-out.md) |
| `G <base64(json)>` | The guest watchdog's state: `{"v":1,"level":"ok\|warn\|alert","summary","updated","load1","ncpu"}` (the host keeps at most 400 characters of the summary). Sent when the level or summary changes (at most every 2 min for the same level), and every 10 min. Lives 30 min; only the newest waits. `wsmd` adds it to `/api/vm/status` as `"watchdog"`. [guest-watchdog.md](guest-watchdog.md) |
| `P <base64(json)>` | Download progress on the Mac: `{"v":1,"active":N,"permille":P,"bundle"}` (permille 0..1000, -1 when the size is unknown; active 0 = idle). Sent on a change, and every 10 s while active. Lives 10 s; only the newest waits. [taskbar-progress.md](taskbar-progress.md) |
| `PONG` | Only as the answer to the host's `PING`. |

`A`, `M` and `G` are snapshots: queueing one deletes any older pending line of the same kind, so only the
newest one is sent. Times to live: `A` 10 min, `M` 1 min, `L` 2 min (like `U`).

`N` fields: every field except `icon_png_b64` is always present (empty string when unknown).
- `id`: token `[A-Za-z0-9._-]{1,64}`. Normally the usernoted record id (decimal). Synthetic ones start
  with `wsm-` (e.g. `wsm-drop-<ms>`: "N more Mac notifications were not shown" after the rate limit).
- `bundle`: the posting app's bundle id (`com.wsm.notify` for WSM's own summary, `com.wsm.watchdog` for the
  guest watchdog's alerts). Use it for the toast's
  click action (`wsmlaunch.exe <bundle>` / `open -b`).
- `app`: display name. `title`, `subtitle`, `body`: plain text, may contain `\n`; already cut to
  256/256/2048 bytes (the host clips to 1024 characters). With the privacy setting `content=title` subtitle/body are empty; with
  `content=none` the title is the app name and the body is "New notification".
- `time_iso`: `YYYY-MM-DDTHH:MM:SSZ` (UTC) when the Mac delivered it.
- `icon_png_b64`: optional 64x64 PNG of the app icon. Left out when `icons=off`, when the icon is unknown,
  or when it is over 256 KB (the host's limit). If a line would exceed the host's 512 KB, it is rebuilt
  without the icon.

Delivery guarantees: at least once. The host **must de-duplicate by `id`**; it keeps the last 512.
The host should answer every `N` with `NOTIFY_ACK <id>` once it has shown, or deliberately dropped,
the toast. Without an ACK, the guest re-sends a notification at most every 30 s until it expires.
Rather than send late, the guest drops a line once its time to live has passed: 10 minutes for `N`,
2 minutes for `U`. The queue holds at most 500 lines. `U` URLs are at most 2048 characters (longer
ones open in the Mac); `N` lines are at most 512 KB.

## Host -> guest

| Command | Effect |
|---------|--------|
| `NOTIFY_ACK <id>` | Forget notification `<id>` (no re-send on the next connection). Unknown ids are ignored. |
| `OPENURL <base64(url)>` | Open the URL in the Mac (link rules decide which app; never sent back to Windows). |
| `PING` | Answered with `PONG` (bridge stdin only; there is no reply path from `host-commands`). |
| `ACTIVATE <bundle>` / `HIDE <bundle>` / `QUIT <bundle>` | Bring to front, hide or quit a Mac app (`wsm_apps watch`). `QUIT` refuses the system UI (Finder, Dock, loginwindow, SystemUIServer, Control Center, ...: `wsm_bundle_quit_protected`). |
| `APPS_SYNC` | Send `A` (and `M`) again now, even if nothing changed. The host sends it after reconnecting. |
| `W <base64(json)>` | The Windows snapshot for WSM Companion (apps, windows, folders, host status), at most 61440 bytes. It is stored in `<support>/host-windows.json`. [companion.md](companion.md) |
| `CLIP <base64(json)>` | Clipboard image or rich text from Windows, same document as `B`. The files are already in `~/Library/Caches/WSM/clip-in/`. Stored as `<support>/clip-in.json` for `wsm_apps watch`, which puts it on the pasteboard. [clipboard.md](clipboard.md) |

Unknown commands and malformed arguments are ignored (logged to the bridge's stderr), so either side can
be upgraded first. Commands longer than 64 KiB are dropped. All of them arrive through `host-commands`
today.

## Loop guard (URLs)

- The guest records every URL it receives through `OPENURL`; if the same URL reaches the link router
  within `loop_guard_seconds` (default 15) it stays in the Mac. `OPENURL` itself never produces a `U`.
- The host should do the mirror image: remember URLs it opened from a `U` line for ~15 s and not turn
  them into an `OPENURL` (e.g. when the Windows default browser is a Mac app through WSM).
- Comparison key: the URL with scheme and host lower-cased and one trailing `/` removed.
- While the reporter runs `pump` (or a bridge runs, or `drain`/`cmd` ran in the last 30 s), the guest
  considers the host present; otherwise links clicked in the Mac open there instead of waiting in the outbox. Details
  and the rules file: [link-router.md](link-router.md).

## Security notes for the host side

- Treat every field as untrusted text (it comes from Mac apps). Escape for XML when building toast XML.
- `U`: only open `http`, `https`, `mailto`, `tel` (what `link_rules.hpp::check_url` allows). Never `file:`,
  `ms-*:` handlers or other local protocol handlers without a user prompt.
- `A`/`M`: names, titles and menu items are untrusted text from Mac apps. `bundle` is validated
  (`macapps::bundle_valid`) before it goes into a command line, and the icon path is a guest path that is
  only ever fetched through `copy_from_guest`.
- `L`: a request from inside the VM. Never act on it without `companion::check_launch`. That rules out
  command lines, paths outside the shared drives, executables, shortcuts and non-web URL schemes, and
  allows at most 10 requests a minute ([companion.md](companion.md)).
- `OPENURL`: the guest allows `http`, `https`, `mailto`, `tel`, `itms-apps`, `itms-beta`, `macappstore`
  and `x-apple.systempreferences`; others are refused.
