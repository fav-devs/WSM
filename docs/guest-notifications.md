# Mac notifications -> Windows toasts (guest side)

Status: implemented and unit-tested on Linux (`sh tests/guest/run-all.sh`); **not yet run in a macOS 26
guest**. The host side (WinRT toasts) is specified in [guest-host-protocol.md](guest-host-protocol.md).

## Pieces

| File | Role |
|------|------|
| `src/wsm-guest-agent/notify/wsm_notify_tap.c` | Polls usernoted's SQLite database, read-only (pure C + SQLite) |
| `src/wsm-guest-agent/notify/wsm_notify_core.c` | Decodes `record.data`, privacy, JSON, rate limit, de-duplication (pure C) |
| `src/wsm-guest-agent/notify/wsm_bplist.c` | Bounded binary-plist reader (pure C) |
| `src/wsm-guest-agent/notify/wsm_notify.m` | `wsm_notify` binary: LaunchAgent loop, app names and icons (AppKit) |
| `src/wsm-guest-agent/notify/com.wsm.notify.plist` | LaunchAgent (Aqua session, background priority) |
| `src/wsm-guest-agent/build-notify.sh`, `install-notify.sh` | Build + sign in the guest; install / on / off / status / uninstall |
| `src/wsm-guest-agent/wsm_bridge.c` | `wsm-guest-agent pump` (run by the host's window reporter): prints the queued `N` lines, runs `NOTIFY_ACK` from `host-commands` |
| `src/wsm-guest/agent/wsm-trim.sh` | Keeps Notification Center when the switch is on |
| `tests/fixtures/notifications/` | Record fixtures (+ generator) used by `tests/guest/test_notify.c` |

## Choosing the mechanism (macOS 26, Intel guest)

| Option | Sees other apps' notifications | Content (title/body) | Extra permission | Robustness | Verdict |
|--------|-------------------------------|----------------------|------------------|------------|---------|
| `UNUserNotificationCenter` | No: only the calling app's own | - | - | - | Not possible |
| `log stream --predicate 'subsystem == "com.apple.usernoted"'` | Yes (events) | No: titles/bodies are `<private>` unless private data logging is enabled (needs a configuration profile / SIP-off `log config`), and the message text changes between releases | admin for `log stream` | Fragile | Rejected |
| Notification Center accessibility tree (banner windows) | Only what is shown as a banner (not "None"/Focus-silenced, not grouped history) | Yes | Accessibility | Breaks on every UI change; misses notifications; needs NC visible in the session | Fallback idea only |
| usernoted database `~/Library/Group Containers/group.com.apple.usernoted/db2/db` | Yes, every delivered notification | Yes (`record.data` binary plist: `app`, `date`, `req{titl,subt,body,...}`) | Full Disk Access for the reader (since macOS 15 the database is in a TCC-protected group container) | Private format, but stable in shape since macOS 10.x; schema discovered at run time | **Chosen** |

Before macOS 15 the database lived at `$(getconf DARWIN_USER_DIR)com.apple.notificationcenter/db2/db`; WSM
targets macOS 26, so only the group-container path is the default (`--db <path>` overrides it).

## How it works

1. `wsm_notify run` (LaunchAgent `com.wsm.notify`) wakes once a second. While the switch file
   `~/Library/Application Support/WSM/notifications` does not start with `on`, it does nothing else
   (the database is not even opened).
2. Opens the database `SQLITE_OPEN_READONLY` (WAL readers never block usernoted), checks the schema with
   `PRAGMA table_info` (`record.rec_id`, `record.data` required; `app.identifier` joined when present).
3. `PRAGMA data_version` tells whether anything was committed since the last poll; only then are rows with
   `rec_id >` the saved watermark read (100 per poll).
4. Each `data` blob is decoded tolerantly (plain dict or NSKeyedArchiver form, short or long key names).
   The app id from the `app` table wins over the one in the blob.
5. Filters, in order: allow/deny lists, content de-duplication (same app + text within 2 s), rate limit
   (per app 4 per 10 s; overall a burst of 8, then 30 per minute; dropped ones are summarized once a
   minute as "N more Mac notifications were not shown").
6. Builds the contract JSON, applies the privacy level, adds the app's display name and a 64x64 PNG icon
   (cached per app), and queues `N <base64(json)>` in the outbox with id = `rec_id`.
7. Saves the watermark (`~/Library/Application Support/WSM/notify-state`). The first run starts at the
   newest record: history is never replayed. If the database is recreated (fewer rows than the
   watermark) it restarts from the newest record.
8. The host's window reporter runs `~/bin/wsm-guest-agent pump` about once a second while lines are
   waiting. pump prints them; the reporter passes them to the host. Each line is deleted when the host
   appends `NOTIFY_ACK <id>` to `~/Library/Caches/WSM/host-commands`. Without an ACK it is sent again
   after 30 s, until its 10 minutes are up ([guest-host-protocol.md](guest-host-protocol.md)).

Failure handling: database missing or no Full Disk Access -> the reason is logged once to
`/tmp/wsm-notify.log`, retries back off to 60 s, and it recovers by itself once the grant exists.

## The switch file (privacy)

`~/Library/Application Support/WSM/notifications`, written by `install-notify.sh --on/--off` (the host
should call that, not edit the file):

```
on                       # first meaningful line: on | off (no file = off)
content=full             # full | title (title only) | none (app name + "New notification")
icons=on                 # app icon in the toast
deny=com.apple.ScreenTimeAgent,com.example.noisy
allow=                   # optional: only these apps
rate=8/30                # burst / per minute
```

`wsm-trim.sh` reads the same file on every connect: `on` keeps `com.apple.notificationcenterui.agent`
(Notification Center), anything else trims it exactly as before. `usernoted` itself was never trimmed.
Notification Center is kept when on because apps decide whether to post based on the user's notification
settings, and some only post while NC is running; whether `usernoted` records notifications without NC
must be verified in the guest (test plan step 4).

## Verifying the record format on macOS 26

The decoder was written from the documented macOS 13-15 layout. On the first run in the guest:

```
~/bin/wsm_notify check            # db=ok, or db=denied with the reason
~/bin/wsm_notify dump             # newest record, decoded: look for app / req.titl / req.body
~/bin/wsm_notify once --print     # what would be sent (nothing is queued)
```

If macOS 26 renamed keys, add them to the key lists in `wn_record_from_plist` and a fixture generated
from the `dump` output to `tests/fixtures/notifications/make_fixtures.py`.

## Limits

- Needs Full Disk Access for `/Users/wsm/bin/wsm_notify` (see [unattended-grants.md](unattended-grants.md)).
  The grant follows the code signature, so the binary must be signed with the stable "WSM Dev Signing"
  identity (`build-notify.sh` does it when the identity exists).
- Private format: a future macOS can change it; the tap then logs "unexpected schema" or forwards
  notifications with empty fields, never crashes.
- Removals (notification dismissed in the Mac) and actions/replies are not forwarded.
- Notifications are read after delivery, so there is up to ~1 s latency.
