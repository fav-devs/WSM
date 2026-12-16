# The WSM menu on the Mac: settings and the full-session menu

All of the Mac's WSM switches live in `wsmg` (docs/guest-bundle.md). A new Mac is set up with
`wsmg install`, and every switch after that is one `wsmg settings` call. The same switches appear in
four places:

| Where | How |
|---|---|
| Terminal | `wsmg settings` (list), `wsmg settings set ID VALUE`, `wsmg settings run ACTION`, `--json` for programs |
| Terminal, interactive | `wsmg menu`: a numbered list. A switch flips, a choice moves to its next value, an action runs, `q` ends it |
| Menu bar | WSM Companion > **Settings**: switches with checkmarks, choices as a submenu, actions as items |
| Windows | The Manager's **Settings > Mac** section: switches, a list for the choice, **Run** for each action with its report |

The full-session account (docs/full-session.md) gets its own small menu. Its main item is
**Log Out and Go Back to Windows Apps**.

## Settings

| ID | Kind | What it does | `set` does |
|---|---|---|---|
| `notifications` | on/off | Mac notifications appear as Windows notifications (needs Full Disk Access for `wsm_notify`) | enables the `notify` agent and runs `install-notify --on`, or `--off` |
| `notify-content` | `full`, `title`, `none` | What a notification shows on Windows: title and text, the title only, or only the app's name | `install-notify --content X`, keeping on/off as it is |
| `links` | on/off | Web and mail links clicked on the Mac open on Windows (rules: `link-rules.json`) | `install-link-router --install` or `--uninstall`. It reads `unavailable` when the Link Router app was not built |
| `apps` | on/off | Running Mac apps and Dock badges on the Windows taskbar, clipboard pictures, dragging files out, screen control for agents | `wsmg agents enable\|disable apps` |
| `companion` | on/off | WSM Companion at login | `wsmg agents enable\|disable companion` (the menu asks first, because it closes itself) |
| `memory-headroom` | small/normal/large | Adaptive memory: room to spare | `wsmg memory set headroom_mib 512\|1024\|2048` (Manager > Resources > Memory > Advanced) |
| `memory-shrink` | slow/normal/fast | Adaptive memory: giving back | `wsmg memory set shrink_step_max_mib 256\|1024\|2048` (Manager > Resources > Memory > Advanced) |
| `watchdog` | on/off | The guest watchdog's history of kernel panics, crashes, crash loops and slowdowns ([guest-watchdog.md](guest-watchdog.md)) | `wsmg agents enable\|disable watchdog` |
| `watchdog-notify` | on/off, off by default | Windows notifications for the watchdog's findings | `wsmg watchdog set notify on\|off` |

| Action | What it does |
|---|---|
| `restart-helpers` | `launchctl kickstart -k` for every enabled helper (Companion included, so its menu restarts) |
| `doctor` | `wsmg doctor`: the menu shows the result |

`wsmg settings --json`:

```json
{"settings":[{"id":"notifications","kind":"toggle","title":"Mac notifications on Windows","detail":"…","value":"on","choices":[]},
             {"id":"notify-content","kind":"choice","title":"What notifications show","detail":"…","value":"full","choices":["full","title","none"]}, …],
 "actions":[{"id":"restart-helpers","title":"Restart WSM helpers","detail":"…"}, …]}
```

Exit codes: 2 for an unknown setting or value, 3 for a setting not available in this build.

The reads come from the same files the commands change: the notifications switch file
(`notifications`, with `content=` on a second line), `install-link-router --status`, and the
enabled agents. A setting changed in Terminal therefore shows in the menu the next time it opens.

WSM Companion runs `~/bin/wsmg settings --json` as the signed-in user, off the main thread. It runs it
whenever its menu opens (at most every 2 s), so the Settings submenu is current by the time the
pointer reaches it. It runs `~/bin/wsmg` and nothing else, and never with a shell around the
arguments.

## From Windows: `/api/guest/settings`

The Manager's Settings > Mac section (`MacSettingsSection`, model `MacSettings.cs`) talks to wsmd. wsmd runs
`~/bin/wsmg settings` in macOS over SSH, as the Mac user, on the request's own thread (the app
library service, like `/api/guest/config`). Requests from web pages are refused.

| Request | Answer |
|---|---|
| `GET /api/guest/settings` | `{"ok":true,"settings":[...],"actions":[...]}`, the list above |
| `POST /api/guest/settings` `{"id":"links","value":"on"}` | Changes one setting, then answers with the fresh list and `"output"` |
| `POST /api/guest/settings` `{"action":"doctor"}` | Runs an action; `"output"` is its report |

Errors are `{"ok":false,"error":...}`:

| Status | Cause |
|---|---|
| 400 | A bad body, or a word that is not a lowercase ID; also wsmg's own refusal (exit 2) |
| 409 | macOS is not running (wsmd never starts it for this); no `~/bin/wsmg` yet; a payload too old for `settings`; a setting not available in this build |
| 500 | Any other wsmg failure, or an answer that is not the expected JSON |
| 504 | macOS did not answer |

`guest_settings.hpp` (pure, tested) builds the commands and checks the answer:

- IDs, values and actions must be a lowercase letter followed by lowercase letters, digits or `-`,
  at most 32 characters. They are quoted before they reach the shell.
- wsmd does not keep its own list of IDs, so a newer payload's settings appear without a Windows
  update; wsmg refuses the ones it does not know.
- The answer is rebuilt from known fields only. Entries with a bad ID or kind are dropped, and
  texts are capped at 300 characters.

The page asks before turning off WSM Companion or the app mirror. After every change it shows the list
the Mac sends back, so the page never shows a switch the Mac did not actually change.

## The full-session account's menu

A full session signs in a second macOS account (`wsmfull`) at the console. That account cannot read the
rootless account's `~/Applications`, so it gets its own system-wide copy of WSM Companion:

`wsmg session-menu install` (run by the host at every full-session start, while the rootless
account is still signed in, with passwordless sudo) does the following:

- copies `~/Applications/WSM Companion.app` to `/Library/Application Support/WSM/WSM Companion.app`
  (owned by root). The copy is refreshed only when it differs, and `wsmg install` refreshes it too;
- writes `/Library/LaunchAgents/com.wsm.companion-session.plist`: `WSMCompanion --session
  --rootless-user wsm` for every Aqua login. `KeepAlive` is set only after a crash;
- creates `/Users/Shared/WSM` with mode 1777 (sticky), where the request file goes.

Other commands: `wsmg session-menu status`, and `wsmg session-menu remove` (`wsmg uninstall` runs it
too). Exit 5 means there is no passwordless sudo; the full session still works, and is stopped from
Windows.

In the rootless account the session-mode Companion exits at once with code 0, and launchd leaves it
stopped. In any other account it shows a menu-bar item:

| Item | What happens |
|---|---|
| **Log Out and Go Back to Windows Apps** | Writes `stop` to `/Users/Shared/WSM/session-request`. The host's full-session monitor (every ~8 s) reads and removes it, then does what **Stop** in the Manager does: it logs this account out, signs the rootless account back in and brings the Windows app windows back. If the request is not taken within 30 s (WSM not running on Windows), the menu offers a plain log out; signing in as `wsm` at the login window then gets the app windows back as well |
| **Log Out…** | macOS's own log out, with its confirmation. The host sees the login window and waits |

### The request file

| | |
|---|---|
| Path | `/Users/Shared/WSM/session-request` (`kSessionRequestPath`, `full_session.hpp`; `kSessionRequest`, `WSMCompanion.m`) |
| Content | `stop` and a newline. Anything else is ignored |
| Host read | `session_request_command()`: a link or anything but a plain file is removed unread. At most 64 bytes of the first line are read, and the file is removed (`sudo -n rm`, else `rm`) |
| When | Only while the console belongs to the full-session account. A stale file is removed at the next start (`session_menu_install_command()`) |

Security: the folder is world-writable, so any local account can write the file. All the file can do
is end the full session, which the person at the console can do anyway with Log Out. The host never
runs or interprets what it reads: it compares the text with `stop`.

## Tests

- `tests/guest/test-wsmg.sh` (Linux, mocked `launchctl`, `sudo` and Link Router) covers:
  - the settings list in text and JSON, get and set for every setting, the refusals (unknown ID,
    bad value, unavailable), restart-helpers and the interactive `wsmg menu`;
  - `session-menu install`: the copy, the plist contents, the request folder's mode, `status`,
    a refresh on `install`, `remove`, and removal by `uninstall`.
- `tests/wsm_full_session_model_tests.cpp`, portable, run by `tests/run-host-model-tests.sh`:
  - request parsing;
  - the generated shell run for real: no request, a request taken once, a too long request, a
    link (removed unread, target kept), a folder in its place;
  - the install command with no `wsmg`, an older `wsmg` and a current one, with its exit code
    passed on.
- `tests/wsm_app_library_tests.cpp` covers `/api/guest/settings` against a fake host:
  - the answer check: bad entries dropped, long texts capped, no list refused;
  - every refusal, none of which reaches macOS;
  - the wsmg exit codes and their messages;
  - the commands run for real against a fake `~/bin/wsmg`: none, too old, and current.
- `tests/manager-winui/unit` covers `MacSettings.cs`: parsing, the friendly choice names, the
  confirmations, and the status badge for each error.
- `tools/mock-wsmd` serves the endpoint, so `scripts/smoke-winui.ps1` opens the page.
- `tests/wsm_full_session_tests.cpp` (Windows) covers the controller: a session started with the
  menu installed, a request from the Mac, then the session stopped and the console back with `wsm`.

## Not verified (needs a Mac or Windows)

- The Companion's Objective-C additions: the Settings submenu, session mode and the log-out Apple
  events. They were syntax-checked against GNUstep with the declarations GNUstep lacks; the
  existing parts of this file were never checked that way either. Build them on a Mac with
  `build-companion.sh`.
- Whether macOS asks for Automation permission before WSM Companion sends the log-out event to
  `loginwindow`. Info.plist has `NSAppleEventsUsageDescription` in case it does.
- The LaunchAgent in `/Library/LaunchAgents` starting the root-owned copy in a fresh `wsmfull` login.
- The Manager page on Windows: it was type-checked against the real WinUI assemblies and its model
  unit-tested, but it has never been opened. Run `scripts/smoke-winui.ps1 -Mock ready -Pages MacSettings`.
