# Guest <-> host line protocol (notifications, URL handoff)

Status: guest side implemented on `feature/guest-automation` (`src/wsm-guest-agent/wsm_bridge.c`,
`common/wsm_outbox.c`), unit-tested on Linux. Not yet run in a macOS guest. The Windows side is written
separately against this document.

## Where the lines travel

Today's live channel from the guest is the JXA window reporter (`kWindowScript` in `window_streamer.cpp`):
an `ssh ... osascript -l JavaScript -` whose stdout carries `S`/`W`/`K`/`A`/`C` lines, with stdin used
only to send the script. The binary-framed `wsm_guest_agent.m` TCP server (port 4445) is not deployed by
`wsmd` (and `wsm_winshot serve` uses that port), so it is not a channel either.

The notification tap and the link router are separate processes that run at other times than any ssh
session, so they never write to a channel directly. They queue lines in a spool, and one process relays
them:

```
wsm_notify (LaunchAgent) ─┐                                    ┌─ ssh stdout ──> host: N / U lines
WSM Link Router.app ──────┼─> ~/Library/Application Support/  ─┤
wsm-guest-agent emit ─────┘   WSM/outbox/*.line                └─ ssh stdin  <── host: commands
                                       ▲
                       wsm-guest-agent bridge  (one per host connection)
```

### What the host runs

Preferred, a long-lived channel, started like the window reporter (same `ssh_base()`, key, port):

```
ssh <ssh_base options> wsm@127.0.0.1 /usr/local/bin/wsm-guest-agent bridge
```

- Read stdout line by line (`\n`, tolerate `\r\n`). Write commands to stdin, one per line, `\n`-terminated.
- The bridge exits when stdin closes (ssh ended) or stdout breaks; nothing is lost: a line being written
  when the pipe broke goes back to the queue, and unacknowledged notifications are re-sent by the next
  bridge. Restart it with the same backoff as the reporter (1 s -> 15 s).
- Only start it when the reporter itself would run (a GUI session exists, not in full-session mode), so
  `OPENURL` lands in the logged-in user's session.

Alternative for hosts that prefer short commands (e.g. through the persistent `quick()` shell):

```
/usr/local/bin/wsm-guest-agent drain                # prints every pending line, exits 0
/usr/local/bin/wsm-guest-agent cmd NOTIFY_ACK <id>  # one command, exits 0 when handled
/usr/local/bin/wsm-guest-agent cmd OPENURL <b64>
```

Polling `drain` every second or two is acceptable; the bridge is better (no ssh round trip per event).

## Guest -> host

| Line | Meaning |
|------|---------|
| `N <base64(json)>` | A Mac notification. JSON object, UTF-8: `{"id","bundle","app","title","subtitle","body","time_iso","icon_png_b64"?}` |
| `U <base64(url)>` | Open this URL on Windows (`ShellExecuteW`, after the host's own scheme allow-list). |
| `PONG` | Only as the answer to the host's `PING`. |

`N` fields: every field except `icon_png_b64` is always present (empty string when unknown).
- `id`: token `[A-Za-z0-9._-]{1,64}`. Normally the usernoted record id (decimal). Synthetic ones start
  with `wsm-` (e.g. `wsm-drop-<ms>`: "N more Mac notifications were not shown" after the rate limit).
- `bundle`: the posting app's bundle id (`com.wsm.notify` for WSM's own summary). Use it for the toast's
  click action (`wsmlaunch.exe <bundle>` / `open -b`).
- `app`: display name. `title`, `subtitle`, `body`: plain text, may contain `\n`; already cut to
  256/256/2048 bytes. With the privacy setting `content=title` subtitle/body are empty; with
  `content=none` the title is the app name and the body is "New notification".
- `time_iso`: `YYYY-MM-DDTHH:MM:SSZ` (UTC) when the Mac delivered it.
- `icon_png_b64`: optional 64x64 PNG of the app icon (left out when `icons=off` or unknown).

Delivery guarantees: at least once. The host **must de-duplicate by `id`** (keep the last ~500 ids), and
answer every `N` with `NOTIFY_ACK <id>` once it has shown (or deliberately dropped) the toast. Lines
are dropped by the guest after a time to live instead of being sent late: `N` after 10 minutes, `U`
after 2 minutes. The queue holds at most 500 lines. A single line is at most 4 MiB.

## Host -> guest

| Command | Effect |
|---------|--------|
| `NOTIFY_ACK <id>` | Forget notification `<id>` (no re-send on the next connection). Unknown ids are ignored. |
| `OPENURL <base64(url)>` | Open the URL in the Mac (link rules decide which app; never sent back to Windows). |
| `PING` | Answered with `PONG`. |

Unknown commands and malformed arguments are ignored (logged to the bridge's stderr), so either side can
be upgraded first. Commands longer than 64 KiB are dropped.

## Loop guard (URLs)

- The guest records every URL it receives through `OPENURL`; if the same URL reaches the link router
  within `loop_guard_seconds` (default 15) it stays in the Mac. `OPENURL` itself never produces a `U`.
- The host should do the mirror image: remember URLs it opened from a `U` line for ~15 s and not turn
  them into an `OPENURL` (e.g. when the Windows default browser is a Mac app through WSM).
- Comparison key: the URL with scheme and host lower-cased and one trailing `/` removed.
- While a bridge runs (or `drain`/`cmd` were called in the last 30 s) the guest considers the host
  present; otherwise links clicked in the Mac open there instead of waiting in the outbox. Details
  and the rules file: [link-router.md](link-router.md).

## Security notes for the host side

- Treat every field as untrusted text (it comes from Mac apps). Escape for XML when building toast XML.
- `U`: only open `http`, `https`, `mailto` (and whatever the host explicitly allows). Never `file:`,
  `ms-*:` handlers or other local protocol handlers without a user prompt.
- `OPENURL`: the guest allows `http`, `https`, `mailto`, `tel`, `itms-apps`, `itms-beta`, `macappstore`
  and `x-apple.systempreferences`; others are refused.
