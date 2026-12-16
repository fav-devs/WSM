# macOS full session

A second way to use WSM besides the per-app windows ("rootless" mode) and the Mac Desktop window
([desktop-mode.md](desktop-mode.md)): the **whole Mac, signed in as its own macOS account**, full screen, started from the
Start menu like turning on another PC. Branch `feature/full-session` (off `feature/all`).

Short version: **Start menu -> "macOS (full session)"**. WSM boots macOS if needed, creates a dedicated account the first
time (no password asked: WSM generates and keeps one), logs the app-window account out, shows the macOS login window (or signs
in for you) and opens the Mac screen full screen. **Stop** logs the full session out and brings the app windows back.

## The honest design: why a swap and not two sessions

macOS can keep several users logged in at once (fast user switching), so the first idea was: leave the rootless account's
session running in the background and switch the console to the new account. Investigated live (macOS 26.7.3 guest):

- `CGSession` (`-suspend`, `-switchToLoginWindow`, `-switchToUserID`), the classic scripting entry, **does not exist on macOS 26**
  (`Menu Extras/User.menu` is gone).
- The session list is readable (`SLSCopySessionList` in SkyLight, see `src/wsm-guest-agent/wsm_session.m`: `wsm_session list`
  prints uid, session id, console flag), but a logged-in session only gets a *login window session* to switch to through
  `logind`/`LFSM*` calls in the private `login.framework`; there is no documented or stable command that creates one, and a
  `SLSSessionSwitchToSessionID` call without a target session does nothing. No supported way found to do it from a script.
- Ending the session is simple and reliable instead: `tell application "loginwindow" to «event aevtrlgo»` run in that user's
  bootstrap (`sudo launchctl asuser <uid> osascript ...`) logs the account out gracefully (apps are asked to quit; an app with
  unsaved changes can block it) and leaves the login window on the console. Verified live: console goes `wsm` -> `root`
  (login window) in about 5 s.

So the chosen design is a **swap**: starting the full session logs the rootless account (`wsm`) out; stopping it logs the full
session account out and signs `wsm` back in. Consequences, all deliberate:

| | |
|---|---|
| CPU/RAM | The best possible: while the full session runs there is no second session, no `wsm_winshot`, no window reporter, no tunnel. |
| Rootless apps | They are closed by the logout (like on a real Mac). If one asks to save, the start stops with a clear message; setting **Force the app-window session to log out** closes it anyway. |
| Going back | `wsm` is signed in again (see below); the window streamer, per-window capture and trim come back by themselves. |
| Not possible | Both sessions at the same time. macOS cannot give two GUI sessions to one screen; the second account would need fast user switching, which is not scriptable on macOS 26. |

Fast user switching is kept as an open item: if Apple ships a scriptable entry again (or a later guest adds one), the controller's
`logout_user` step is the only place that changes.

### How each sign-in happens

- **Leaving rootless**: graceful logout, then the login window. The Windows side opens the Mac screen full screen immediately.
- **Sign in = "Login window"** (default): the person types the account name and password themselves. The password is shown only on
  *Reveal* in the Manager.
- **Sign in = "Sign in automatically"**: WSM types the account name, Tab, the password and Enter into the login window with the
  same QMP key events the installer uses (`QmpUnixClient::type_ascii_text`). It never touches `/etc/kcpassword` or
  `autoLoginUser`: **boot auto login stays the rootless account**, so a restart, a crash or a daemon restart always lands in a state
  WSM understands. The login window shows *Name and Password* fields (`SHOWFULLNAME`), which is what makes typing deterministic;
  one system preference, not an account change.
- **Back to rootless**: log the full-session account out, type `wsm` and its saved password into the login window, wait for the
  console to be `wsm`. If that does not finish in 60 s, WSM runs a clean `shutdown -r now`: the rootless account logs in by
  itself at boot. Never a power-off.

## Entry points

| | |
|---|---|
| Start menu | **macOS (full session)** (created once at first start of the daemon; `runtime\config\full-session-shortcut` records that, so deleting the shortcut by hand sticks; the Manager switch recreates it). Runs `wsmlaunch.exe --full-session`; with resource profiles on and a restart needed, it asks first. |
| Manager | Mac > Desktop -> **macOS full session** card, and the **macOS full session** button in the Apps header. |
| Tray | "macOS full session (start / stop)": starts; shows the screen when it is running without one; stops when the screen is open. |
| CLI | `wsm session start [--restart-for-profile] | stop | show | status | settings [json]` (exit code 3 = restart needed, same as `wsm desktop`). |
| Mac menu bar (in the full session) | WSM Companion > **Log Out and Go Back to Windows Apps**: the same as Stop (docs/wsm-menu.md). Installed by `wsmg session-menu install` at every start; without passwordless sudo or a current guest payload it is missing and Stop stays on Windows. |
| HTTP | `GET /api/session`, `POST /api/session/start` (`{"restart_for_profile":true}`), `/stop`, `/show`, `GET/POST /api/session/settings`, `POST /api/session/shortcut` (body `true`/`false`). |

`GET /api/session`:

```json
{ "state": "login_screen", "active": false, "busy": false, "rootless_suspended": true, "password_saved": true,
  "note": "", "error": "", "desktop_open": true, "vm_running": true, "shortcut": true,
  "settings": { "account": "wsmfull", "sign_in": "login_window", "admin": false, "force_logout": false,
                "match_windows_region": true, "set_time_zone": false, "desktop_profile": true } }
```

States (`full_session.hpp`, unit tested): `off -> starting_vm -> preparing_account -> leaving_rootless -> login_screen ->
signing_in -> active`, `active -> stopping -> returning_rootless -> off`, `failed` from anywhere (retry with Start). `409`
answers: `restart_required` (with `from`/`to`), `busy`, or the reason.

## The account

- Name: `wsmfull` by default, a setting (`^[a-z][a-z0-9_]{0,30}$`, never `wsm`, `root`, `admin` or a system name; unit tested).
  Standard by default; **Administrator** is a switch. The account is created with `sysadminctl -addUser` run as root over the
  runtime's ssh alias (the same passwordless-sudo channel WSM already uses), then the home folder with `createhomedir`.
  sysadminctl prints a harmless `-14120` about the secure token on a FileVault-less runtime; the record, the password and the
  home exist afterwards (verified live: `UID 502`, `dscl . -authonly` OK).
- **Password**: 24 characters from a 56-symbol alphabet without look-alikes (`0 O 1 l I`): about 139 bits, from
  `BCryptGenRandom` with rejection sampling (no modulo bias; unit tested). Stored only as a **DPAPI** blob
  (`runtime\config\full-session\password.dpapi`, current Windows user, with an entropy tag). It travels to macOS only inside the
  stdin of an ssh session as base64, never in a command line, never in the HTTP API (`GET /api/session` has `password_saved` only),
  never in a log (tested: status JSON and every log line are checked against the real password). The Manager shows it only after
  **Reveal** (Mac > Desktop; read natively through `wsm_manager_bridge.dll`, `wsm_bridge_session_password_read`, never over
  HTTP; it hides again after 30 s).
  If the saved password is lost, the next start resets the account's password to a new one (`dscl . -passwd`, root).
- The rootless account `wsm` is never modified: not its password, groups, keychain, `kcpassword` or auto login.

## First login without Setup Assistant (provisioning)

`wsm-fullsession-account.sh` (runs on stdin, idempotent) writes, for the new account, the same Setup Assistant keys the rootless
account has after its own setup (`DidSee*`, `LastSeen*ProductVersion` = `sw_vers`, `LastSeenBuddyBuildVersion` = build), chowned to
the account, plus language, locale and keyboard layout from Windows (`GetUserDefaultLocaleName`, `GetKeyboardLayout`; a table of
common layouts, US otherwise). `/var/db/.AppleSetupDone` already exists on a set-up runtime. The **time zone** is a machine-wide
setting, so it is **off** by default (the clock of the rootless account would change too); a switch sets it from Windows
(IANA name through ICU `ucal_getTimeZoneIDForWindowsID`).
Not verified live: the first login of a brand new account reaching the desktop with no panel (see *Live status*).

### What Reims-Go does that WSM does not (and the other way round)

Reims-Go ([Nwflower/Reims-Go](https://github.com/Nwflower/Reims-Go), Apache-2.0) runs a full macOS desktop in a VM window and
provisions the admin account at **first boot** through a read-only provisioning volume (`REIMSPROV`) read by a guest agent and
OpenDirectory, skipping Setup Assistant, storing only a salted PBKDF2-SHA512 hash, no autologin and no passwordless sudo.
Compared with WSM:

| Reims-Go | WSM today |
|---|---|
| Account created **before the first login** from a provisioning disk: no Setup Assistant ever runs | WSM's rootless account is created by driving Setup Assistant with the screen (QMP clicks) at install; the *full-session* account is created **after** install over ssh (`sysadminctl` + prefilled `SetupAssistant` keys), which is the equivalent for a runtime that already exists |
| Only a password **hash** leaves the Windows side | The new account's password is generated locally and sent over the loopback ssh once; the plain text is kept only as a DPAPI blob so the login window can be typed |
| No autologin, no passwordless sudo | WSM's runtime has both for the rootless account (needed for its ssh automation); the full session adds **no** new autologin or sudo rule |
| Region/keyboard/time zone prefilled at first boot | Same for the new account (language, locale, keyboard; time zone opt-in) |
| Per-VM QMP socket | Already the case (`wsm-in.sock`, `wsm-cap.sock`, `qmp.sock`) |
| Provisioning volume = a disk image attached read-only | Not used; ssh already exists. For a **first install** a provisioning volume could create *both* accounts and skip the Setup Assistant automation entirely (the biggest source of install fragility): worth doing, not in this change |

## Rootless machinery that stops (and comes back)

`WindowStreamer::set_full_session(true)` (called through the controller):
window reporter (JXA) killed and not restarted, windows closed and parked, `wsm_winshot` client stopped (no ssh tunnel retries),
trim / prewarm / icon fetch / share mount / app scan not run, the "runtime at the login window for 120 s: restart it"
recovery **disabled** (that rule would have rebooted the VM in the middle of the full session's login window; verified on the
installed daemon: it does), idle pause and idle shutdown blocked (a full session has no app windows by design), `watching` kept
true so clean shutdown (`Shut down`, tray, quit) still works. `set_full_session(false)` starts the winshot client again and
makes the watch loop detect the session and run trim, prewarm and the share mount like after a boot.
The helper LaunchAgent `com.wsm.winshot` is per-user (Aqua), so it only ever runs in `wsm`'s session: with `wsm` logged out it
does not exist, nothing to stop. In the full-session account: Dock visible, menu bar visible, Spotlight normal, no trim
side effects (`wsm-trim.sh` only runs through the rootless watch loop for `wsm`).
A daemon restart in the middle of a session re-adopts it (`runtime\config\full-session.json` holds the state; the controller
checks the console owner before trusting it); a console that is `wsm` again ends it.

## Resource profiles

With profiles on, the full session uses the **desktop** profile (setting *desktop_profile*), through the same rules as the Mac
desktop: a running macOS with less is **never** restarted silently (`409 restart_required`, Yes/No in the Start menu launcher,
`--restart-for-profile`), the restart is the clean shutdown path. With profiles off nothing changes.

## Manager

Mac > Desktop -> **macOS full session**: status and Start/Stop/Show screen; Sign in (Login window / Sign in automatically); account
name (validated while typing, locked while the session runs); Administrator; **Account password** with Reveal/Copy; use my
Windows language and keyboard; also set the Mac time zone; force the app-window session to log out; Start menu shortcut.
In the WinUI Manager this is the full session part of the Desktop section of the Mac page (`Sections/DesktopSection.xaml`). The mock daemon
(`node tools/mock-wsmd/server.mjs 17421`, `/mock?scenario=session`; `&signin=auto`, `&fail=1`, `&speed=8`) serves its states.

## Tests

`wsm_full_session_tests`: account naming and reserved names, password generation (length, alphabet, entropy >= 128 bits,
rejection sampling, failing RNG yields nothing, 2000 unique), settings parsing/merging/rollback, the state machine and console
classification, script variable quoting, DPAPI round trip (the blob does not contain the password), and the controller against a
fake guest: login-window flow, auto sign-in typing, refused logout (nothing forced), forced logout, profile restart consent, typed
login failing -> clean restart, account name rules while running, that the password never reaches the status or the log, and the Mac
menu's request stopping the session. `wsm_full_session_model_tests` (portable) runs the request and menu-install shell for real.
Manager flows were in `tools/ui-mock/flows.mjs` (removed with the web Manager; the WinUI Manager is checked with `scripts/smoke-winui.ps1` against `tools/mock-wsmd`).

## Live status (real VM, macOS 26.7.3, guest very loaded by other work: load average 30-300)

Exercised by hand with the same steps the controller runs (ssh + QMP key events), **not** through the new daemon (the
installed binaries were not touched, so the new API/tray/shortcut/CLI and the desktop window were **not** run live):

- Account `wsmfull` created with `sysadminctl` (UID 502, standard), password set and verified with `dscl . -authonly`, home with
  `createhomedir`, Setup Assistant keys + language/keyboard written, owner `wsmfull:staff`. The rootless `wsm` account was not modified.
- Graceful logout of `wsm` with `aevtrlgo`: console `wsm` -> `root` (login window) in 5-8 s on a calm guest (50 s once under load 100).
- Login window with `SHOWFULLNAME`: Name and Password fields, Name focused. Typing `wsmfull`, Tab, the password, Enter through
  `wsm-in.sock`: console became `wsmfull` 4 s after typing; `wsm_session list` showed `uid=502 console=1 logindone=1`.
- **First login of the new account went straight to its desktop, no Setup Assistant**: Finder menu bar, Dock, SystemUIServer and
  ControlCenter started for `wsmfull` (screenshot taken over QMP). The first paint took ~2 minutes because the guest was at
  load 50-60.
- **Return trip works**: graceful logout of `wsmfull` (3 s to the login window), typing `wsm` and its saved password: console `wsm` again 24 s after the logout was sent (`wsm_session list`: `uid=501 console=1`). The streamer of the installed daemon then re-detected the session by itself.
- No `wsm_winshot`, osascript reporter or any other process of the rootless account existed while `wsmfull` owned the console
  (the rootless session is gone; nothing to stop).
- **Found on the installed (old) daemon**: its "runtime at the login window for 120 s: restart it" rule rebooted the VM during my
  first attempt (the login of a new account under load took longer), and its idle rule shut the VM down while it had no app windows.
  Both are gated in this change (`set_full_session`).

Not verified live: fast user switching (impossible, see above), `wsm session start` end to end, the full-screen desktop window
showing the login window / session, the Start menu shortcut, the Manager card against the real daemon, auto sign-in as the
controller does it (the typing was done by an equivalent script), a stop/force-logout of an app asking to save, resource-profile
restarts with a full session, daemon restart in the middle of a session.

Measured CPU cost: not meaningful here (the guest was at load 30-60 from unrelated work); the design avoids the question: no
second session exists. A fast-user-switching design would keep every rootless process (`WeatherWidget`, `chronod`,
`NotificationCenter`, `homed`, Safari...) alive in the background.

## Install / test (needs the owner)

1. Close macOS cleanly (Manager *Shut down*), swap `wsmd.exe`, `wsm.exe`, `wsmlaunch.exe`, `WsmManager.exe` and the `ui` and
   `src\wsm-guest` folders for the build of this branch, start WSM.
2. Start menu -> **macOS (full session)** (or `wsm session start`). Expect: macOS boots (if off), the screen opens full screen
   on the login window; sign in with the password from the Manager's Mac > Desktop -> Reveal (or let *Sign in automatically* do it).
3. In the session: Dock and menu bar visible; **Ctrl+Alt+M** closes/opens the picture, `wsm session stop` (or the tray) logs out and
   returns to app windows; open a Mac app from the Start menu to confirm rootless is back.
4. If anything is stuck at the login window: `wsm session stop`; worst case Manager *Shut down* then start again (the rootless
   account logs in at boot).

## Known gaps

- No simultaneous sessions (see above).
- Auto sign-in types into the login window: it needs the login window's Name field focused (WSM waits 5 s after the window process
  appears); on a very loaded PC raise it. A typed-login failure falls back to showing the login window (forward) or a clean restart (back).
- Keyboard layout prefill only for the layouts in the table; the host still sends physical keys as a US keyboard (see desktop-mode.md).
- The macOS "Apple Account" and similar sign-in prompts after first login depend on the macOS version; the `DidSee*` keys cover the
  ones the rootless account shows.
