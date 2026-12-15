# URL handoff between macOS and Windows (WSM Link Router)

Status: implemented and unit-tested on Linux (`tests/guest/test_link.c`, `test-link.sh`,
`test-link-install.sh`). The Objective-C app (`WSMLinkRouter.m`) and the LaunchServices calls have
**not been compiled or run on macOS yet** (see the first-run test plan at the end).

## What it does

| Direction | How |
|-----------|-----|
| Mac -> Windows | "WSM Link Router.app" is the Mac's default app for `http`, `https`, `mailto`, `tel` and HTML files. Each link is routed by rules: to Windows (a `U <base64(url)>` line that the host's window reporter collects with `wsm-guest-agent pump`; the host opens it with its default browser), or to a real Mac app. |
| Windows -> Mac | The host appends `OPENURL <base64(url)>` to `~/Library/Caches/WSM/host-commands`; the next `pump` runs it. The guest opens it in the Mac app the rules choose (default: the browser/mail app that was the default before the router), in the logged-in user's GUI session. |

The wire format is in [guest-host-protocol.md](guest-host-protocol.md); nothing in this document
changes it.

```
Mac app click -> LaunchServices -> WSM Link Router.app -> wl_decide()
     |  windows: outbox/…-U.line -> wsm-guest-agent pump (run by the host's window reporter)
     |           -> "U <b64>" -> host ShellExecuteW
     |  mac:     NSWorkspace open with the saved browser (never the router itself)
host "OPENURL <b64>" -> host-commands -> pump -> allow-list -> loop-guard record -> open -b <app> <url> (GUI session)
```

## Files

| File | Role |
|------|------|
| `src/wsm-guest-agent/link_router/wsm_link.{h,c}` | Routing core: URL parsing, rules, decisions, loop guard (pure C, tested on Linux) |
| `link_router/wsm_link_open.{h,c}` | OPENURL handler for the bridge, `wsm-guest-agent route` / `emit-url`, opening in the GUI session |
| `link_router/WSMLinkRouter.m`, `Info.plist` | The app (faceless, quits 10 s after the last link) and its LaunchServices CLI mode |
| `link_router/build-link-router.sh` | Builds and signs `WSM Link Router.app` (WSM Dev Signing, like the other helpers) |
| `link_router/install-link-router.sh` | `--install [--plist]`, `--status`, `--uninstall`, `--dry-run` |
| `link_router/link-rules.example.json` | Example rules (installed as `link-rules.json` if none exists) |

`wsm-guest-agent` (built by `build-notify.sh` or `make`) now includes the link code: `OPENURL` works
as soon as the new agent binary is in `~/bin` (`install-notify.sh --install` puts it there), even
without the app. The router's `U` lines also leave through that binary's `pump`.

## Rules: `~/Library/Application Support/WSM/link-rules.json`

```json
{
  "version": 1,
  "default": "windows",
  "loop_guard_seconds": 15,
  "when_disconnected": "mac",
  "mac_browser": "com.apple.Safari",
  "windows_schemes": ["http", "https", "mailto", "tel"],
  "mac_handlers": { "mailto": "com.apple.mail" },
  "rules": [
    { "host": "apple.com", "action": "mac" },
    { "match": "icloud.com", "target": "mac" },
    { "contains": "redirect_uri=http%3A%2F%2Flocalhost", "action": "mac" },
    { "prefix": "https://github.com/settings", "action": "app:com.google.Chrome" }
  ]
}
```

- **Rules** are tried in order and the first match wins. A rule's fields must all match:
  - `scheme`: exact, case-insensitive;
  - `host` (or `match`, the Windows side's name): the same meaning as the host's link rules
    (`link_rules.hpp`), so one list can be kept for both sides. No userinfo or port.
    - `example.com`: that host and its subdomains;
    - `*.example.com`: subdomains only;
    - `=example.com`: that host only.
  - `prefix`: the URL (with its scheme and host lower-cased) starts with this; the rest is case-sensitive;
  - `contains`: a substring, ASCII case-insensitive.
- **Actions** (`action`, or `target` as on the Windows side):
  - `windows`;
  - `mac`: the saved or default app for that scheme;
  - `app:<bundle id>`: a specific Mac app.
- **Settings**, all optional:
  - `default`: what happens when no rule matches. It applies only to schemes in `windows_schemes`; every other scheme (`facetime`, …) stays in the Mac.
  - `windows_schemes`: what the host opens. It must match the host's own allow-list: http, https, mailto and tel (the default).
  - URLs longer than 2048 characters always stay in the Mac: the host refuses them.
  - `loop_guard_seconds`: 0..3600; 0 turns the guard off.
  - `when_disconnected`: `mac`, or `queue` to keep the URL for 2 minutes in case the host connects.
  - `mac_browser`: the app used for http/https when the action is `mac`.
  - `mac_handlers`: scheme -> bundle id.
- **Comments**: keys that start with `_`, plus `comment` and `note`, are ignored.
- **Mistakes**:
  - An invalid rule (unknown key, bad action, no match field, a host that is only `*`, `*.` or `=`) is skipped and logged. The other rules still apply.
  - If the file is not valid JSON at all, it is ignored and the defaults are used.
  - Problems show in the router's log (`log show --predicate 'process == "WSMLinkRouter"'`) and on the stderr of `wsm-guest-agent route --dry-run <url>`.
- **Built-in safety**, which no rule can override:
  - **The router never opens a link with itself.** `app:com.wsm.linkrouter`, or a saved handler that points at the router, is replaced by Safari, Mail or FaceTime.
  - **Local links stay in the Mac.** `file:` URLs (HTML documents) always open in the Mac browser; Windows cannot see Mac paths.
  - **Unsafe URLs stay in the Mac.** A URL that is not clean, printable ASCII, or that is longer than 32 KiB, is never sent to Windows. (LaunchServices hands the app percent-encoded URLs.)

Test a rule without clicking anything:

```bash
~/bin/wsm-guest-agent route --dry-run 'https://support.apple.com/x'
```

The command prints `mac	com.apple.Safari	rule 1`.

### Where "mac" links go

The app is chosen in this order:

1. `mac_browser` (web links only);
2. `mac_handlers[scheme]` from the rules file;
3. `link-handlers.json`, the defaults saved at install, for example Chrome if Chrome was the browser before;
4. Apple's app for the scheme: Safari, Mail or FaceTime;
5. for other schemes, LaunchServices' choice, excluding the router.

### Is a host listening?

- **Why it matters:** a link sent to Windows while no host is connected would sit in the outbox and
  expire after 2 minutes.
- **How the guest knows:** every `pump` touches `<support>/host-seen`; the host's window reporter runs
  it at least every 10 s. A bridge does the same every 5 s, and `drain`/`cmd` on every call. If the
  file is older than 30 s, the router opens the link in the Mac (`when_disconnected: "mac"`).
- **What the host must do:** nothing beyond running its window reporter (`kWindowScript`, which runs `pump`).

## Loop guard

- **On the guest side:**
  - Every `OPENURL` is remembered for `loop_guard_seconds` in `<support>/link-guard`. The file holds
    FNV-1a hashes and times, not the URLs.
  - If the same URL comes back to the router within that window, it is opened in the Mac and not
    sent to Windows. This happens when Windows asks the Mac to open a link and the Mac's default is
    the router.
  - The comparison key is the URL with its scheme and host lower-cased and one trailing `/` removed,
    as in the protocol document.
- **On the host side**, the mirror image: remember URLs opened from `U` lines for ~15 s and never turn
  them into `OPENURL`.

## OPENURL details

- **Allowed schemes:** `http`, `https`, `mailto`, `tel`, `itms-apps`, `itms-beta`, `macappstore` and
  `x-apple.systempreferences`. Everything else is refused: `file:`, `javascript:`, `ssh:`, `smb:`, …
- **Rejected input:** bad base64, a NUL byte, control characters or spaces. The bridge logs only the
  scheme and host, never the full URL.
- **Which app opens it:** `app:` rules apply; `windows` rules do not (Windows already decided);
  otherwise the "mac" app above.
- **How it is opened:** as `sudo -n launchctl asuser <uid> sudo -n -u <user> /usr/bin/open -b <app> <url>`
  (the same form as the host's `gui_open_command`).
  - Fallback 1: plain `open -b`.
  - Fallback 2: `open <url>`.
  - The child process gets `/dev/null` as stdin and sends its stdout to stderr, so the bridge
    protocol is never corrupted.

## Making the router the default (and the macOS confirmation dialog)

`install-link-router.sh --install` does the following:

1. copies the app to `~/Applications`;
2. registers it with `lsregister -f`;
3. saves the current default apps to `link-handlers.json`. Earlier saved values are kept, so a second
   install never records the router as "previous";
4. calls `LSSetDefaultHandlerForURLScheme` for `http https mailto tel` and
   `LSSetDefaultRoleHandlerForContentType` for `public.html` / `public.xhtml`. Both run through the
   app's own CLI mode (`WSMLinkRouter --set-handler …`), in the GUI session.

**The dialog.** Changing the handler for `http`/`https` makes macOS (CoreServicesUIAgent) ask:
*"Do you want to change your default web browser to “WSM Link Router” or keep using “Safari”?"*

- The change only happens when **Use “WSM Link Router”** is clicked.
- `mailto`, `tel` and the document types change without a dialog.
- There is no configuration profile payload that sets the default browser, so MDM cannot
  pre-approve it either.

**Unattended options:**

1. **`--plist` (preferred, at provisioning):** write the choice straight into
   `~/Library/Preferences/com.apple.LaunchServices/com.apple.launchservices.secure.plist`, the
   `LSHandlers` entries `{LSHandlerURLScheme, LSHandlerRoleAll, LSHandlerPreferredVersions}`. This is
   done by `WSMLinkRouter --write-ls-plist`; a backup of the original file goes to
   `<support>/launchservices.secure.plist.orig`.
   - No dialog is shown.
   - The file is read when `lsd` starts, i.e. at the next login. The host follows with a logout
     (`aevtrlgo`, as `full_session_ctl.cpp` does; autologin brings the session back) or a reboot.
   - A running `lsd` can rewrite the file from memory before it exits. So right after
     `--install --plist`, the host must log out within a minute, and then check with `--status` after
     the next login.
2. **Host clicks the dialog through QMP**, like the other first-run dialogs: take a screenshot, find
   the "Use …" button, click it. Which button is the default (Return) is **not verified on macOS 26**.
3. **The user clicks it once.** The Manager can say "macOS asks once whether WSM may route links;
   choose Use WSM Link Router".

`--uninstall` puts back the saved apps (or Apple's defaults) **only for the schemes still pointing at
the router**, so a choice the user made later is kept. It also unregisters and removes the app. The
rules file is kept. Switching the browser back to Safari shows the same dialog.

## Host requirements (Windows side)

Done on `feature/all` (`feature/notify-links-misc`), plus the reporter hook from this branch:

1. The window reporter runs `pump` and passes `U` lines to the watch loop, which opens them after
   its own checks (`link_rules.hpp`: http, https, mailto, tel; at most 2048 characters; loop guard).
2. To open a Windows link in the Mac, `send_guest_command("OPENURL <base64(url)>")`. Expect no reply;
   the guest runs it within about a second.
3. Deploy the helpers, in the same flow as `wsm_winshot`:
   - `sh link_router/build-link-router.sh`
   - `sh link_router/install-link-router.sh --install --plist`
   - log out (or reboot)
   - `install-link-router.sh --status`
4. Settings: "Open Mac links in Windows" runs `--install`, or `--uninstall` when turned off.
   "Rules…" edits `link-rules.json`. The file is re-read for every link, so no restart is needed.

## First-run test plan (on a WSM guest, never on a real Mac)

1. Build:
   - `make -C src/wsm-guest-agent` compiles without errors;
   - `sh link_router/build-link-router.sh` builds the app, and `codesign -dv` shows "WSM Dev Signing";
   - `plutil -lint` passes.
2. Router CLI: `WSMLinkRouter --get-handler http` prints the current browser.
3. Install:
   - `install-link-router.sh --install`, then answer the dialog;
   - `--status` shows `http -> com.wsm.linkrouter (router)`;
   - `link-handlers.json` holds the previous browser.
4. Route a link to Windows:
   - with the Windows host connected (its window reporter runs `pump`), `open https://example.com` in Terminal;
   - the host log shows a `U` line and Windows opens the page;
   - `log show --last 1m --predicate 'process == "WSMLinkRouter"'` explains the decision.
5. Rules and fallbacks:
   - a rule `{"match":"apple.com","target":"mac"}` keeps apple.com and its subdomains in Safari;
   - stop the host (or `mv ~/bin/wsm-guest-agent` aside), wait 30 s: links open in Safari.
6. OPENURL:
   - the host sends `OPENURL` for `https://example.com` (a line in `~/Library/Caches/WSM/host-commands`):
     Safari opens it in the GUI session within about a second;
   - immediately `open https://example.com` in the Mac: it stays in Safari (loop guard).
7. `--uninstall`: the previous browser is back (after the dialog) and the app is gone.
8. `--install --plist` on a fresh guest, then log out and back in: `--status` shows the router with
   no dialog.
