# Mac notifications and link handoff (Windows side)

Branch `feature/notify-links-misc`. The macOS side is written on `feature/guest-automation`. Both follow this contract.

## Contract

Guest to host, one line each on the guest line channel (the same one that carries `C <base64>` clipboard lines; parsed in
`WindowStreamer`'s watch loop, `window_streamer.cpp`):

| Line | Meaning |
|---|---|
| `N <base64(json)>` | A Mac notification: `{id, bundle, app, title, subtitle, body, time_iso, icon_png_b64?}`. `id` is required and must be unique per notification; `icon_png_b64` is optional, must be a PNG, at most 256 KB. The whole line is limited to 512 KB. |
| `U <base64(url)>` | Open this URL on Windows. http, https, mailto and tel only, at most 2048 characters. |

Host to guest: `NOTIFY_ACK <id>` (the host is finished with that notification, shown or dropped) and
`OPENURL <base64(url)>` (open this on the Mac). The host appends each command as one line to
`~/Library/Caches/WSM/host-commands` in the guest, over the persistent SSH shell (`WindowStreamer::send_guest_command`).
The guest agent should tail that file (truncate or rotate it after reading). If the guest team prefers another transport,
only `send_guest_command` changes.

## Notifications

* Parsing, rules, dedupe and rate limits are pure code in `notify_rules.hpp`, unit tested by `wsm_notify_tests`.
* Off by default. `GET/POST /api/settings/notifications` (body is JSON or `on`/`off`), stored in
  `runtime\config\notifications.json`. Per-app rule per bundle id: show, show without sound, mute. Global cap 20 per minute and
  6 per app per minute (configurable); an id seen in the last 512 notifications is dropped.
* Do Not Disturb: the toast is skipped when Windows Focus Assist reports priority-only or alarms-only (the undocumented
  `WNF_SHEL_QUIETHOURS_ACTIVE_PROFILE_CHANGED` state, best effort) or when `SHQueryUserNotificationState` says a full-screen app,
  game or presentation is running. Setting "Respect Do Not Disturb" turns this off.
* "Show the message text" off replaces the content with "New notification".
* Toast: WinRT `ToastNotification` from the unpackaged exe. The AUMID is `WSM.Notifications`, attached to a Start menu shortcut
  `WSM Mac notifications.lnk` that is created the first time (that shortcut is what lets Windows accept the toast). The icon is
  `runtime\apps\icons\<bundle>.png`, else the PNG sent in the line. Clicking uses protocol activation `wsm-app:<bundle>`, which
  `wsmlaunch.exe` handles as "open that Mac app" (same path as a Start menu shortcut).
* Test without a Mac: `wsm notify --test "title" "body" [bundle]` (works without the daemon) or the Settings button
  (`POST /api/notify/test`).
* CLI: `wsm notify status|on|off|mute|silent|unmute <bundle>`.

## Links

* `U` lines open in the default Windows browser through `ShellExecuteW`, only when "Open links from Mac apps in your Windows
  browser" is on (`mac_to_windows`, off by default). Hosts in `ask_first` show a confirmation box first.
* Allowlist (`link_rules.hpp::check_url`): http, https, mailto, tel; refuses `file:`, `javascript:`, custom schemes
  (`ms-settings:`, `vscode:` ...), UNC paths (`\host\share`, `//host`), `user@host` forms, spaces and control characters,
  anything over 2048 characters. Checked again right before `ShellExecuteW`.
* Gates: at most 10 opens per minute; the same URL twice within 1.5 s is dropped; a URL sent one way is refused if it comes back the
  other way within a minute (loop guard).
* Windows to Mac: `wsm open-url <url> [--mac]` and `POST /api/open-url` send `OPENURL <b64>`. The rules decide where a link goes:
  `GET/POST /api/settings/links` with the guest `link-rules.json` shape `{rules:[{match:'github.com', target:'mac'|'windows'}],
  default:'windows'}` plus `mac_to_windows` and `ask_first`. `github.com` also matches subdomains, `*.x.com` subdomains only, `=x.com`
  that host only. `--mac` forces the Mac. Stored in `runtime\config\link-rules.json`.
* Windows default handler without changing the default browser (HKCU only): protocol `wsm-open:<percent-encoded url>`, and an
  "Open in macOS" verb on `.url` internet shortcuts. Both call `wsmlaunch.exe`, which posts to `/api/open-url`.
  Registered when the settings are saved and by the toast test; removed by `unregister_link_handlers()` (uninstall).
* CLI: `wsm links list|add <host> mac|windows|remove <host>|default mac|windows|mac-to-windows on|off|ask <host>`.

## What was run

Run for real on this PC: unit tests (`wsm_notify_tests`), the toast (`wsm notify --test` reached the Windows notification store
as `WSM.Notifications`; the banner itself was hidden by Focus Assist here), the Manager UI against the mock
(`tools/ui-mock/flows-notify.mjs`, screenshots in `docs/media/notify-links/`; that was the web Manager, since removed: the WinUI
Notifications and Links pages replace it). Needs a Mac: everything that starts from a `N`/`U`
line, `NOTIFY_ACK`/`OPENURL` delivery, click-to-focus of a real Mac app.

Manual test with a Mac: turn Notifications on in Settings, then in the guest `osascript -e 'display notification "hi" with title "t"'`
(once the guest agent forwards it): a toast appears with the app icon; click it, the app comes forward.
