# App library: the Mac Apps folder, "Open with WSM" and app updates

The app library is the part of WSM that keeps the Windows side of installed Mac apps in order and keeps the apps
current. It adds four things on top of the existing installer (`AppInstaller`, `wsm-install.sh`):

1. **A "Mac Apps" Start menu folder** that always lists every installed Mac app, like WSA's app folder.
2. **"Open with WSM"** for `.dmg`, `.pkg`, `.mpkg`, `.zip`, `.tar(.gz)` and `.app`: WSM shows what the file holds before it
   installs anything, and remembers each file by checksum.
3. **"Add to WSM"** in Explorer's right-click menu for those types (HKCU only, no administrator rights).
4. **Updates** for apps that came from Homebrew, the Mac App Store, a Sparkle feed or a download URL. They are checked
   on a schedule and applied by the policy you choose. Each update keeps the previous version so it can be undone.

Every setting here is also in `wsm.toml`, under `[apps]` and `[integration]` (see [wsmfile.md](wsmfile.md)).

## Where things live

| What | Where |
|------|-------|
| Model, schedule, plans, parsers (pure C++, tested on Linux) | `src/wsm-runtime/include/wsm/app_library.hpp` |
| Endpoints and jobs (pure C++, tested with a fake host) | `src/wsm-runtime/include/wsm/app_library_api.hpp` |
| Windows side: Start menu, registry, timer, HTTP threads | `src/wsm-runtime/src/app_library_service.{hpp,cpp}`, wired in `app_library_wiring.hpp` |
| Confirmation before installing | `src/wsm-runtime/src/launcher_confirm.inc` (in `wsmlaunch.exe`) |
| Manager | Apps page: update badges, Updates menu, App settings (`Sections/LibrarySection.Updates.cs`, `MacLibrary.cs`) |
| Guest helpers (POSIX sh, copied to `~/Library/Caches/WSM/lib`) | `src/wsm-guest/agent/wsm-lib-{common,inspect,meta,pkg,update}.sh` |
| State | `runtime\config\app-library.json`: sources, policies, history, inspect cache, settings |
| Tests | `tests/wsm_app_library_tests.cpp`, `tests/guest/test-app-library.sh` (mocks in `tests/guest/mock-apps/`) |

## The Mac Apps folder

A reconciler keeps `%APPDATA%\Microsoft\Windows\Start Menu\Programs\<folder>` (default **Mac Apps**) equal to the
app registry (`runtime\config\apps.json`). It runs:

- when wsmd starts;
- within about 20 seconds of any change to the installed apps, whoever made it (the library, Explorer double-click,
  `wsm` CLI, the Manager, wsmd's background scan of Apple's apps);
- after any library install, update or rollback;
- every 6 hours as a full check.

The reconciler (`plan_shortcuts`):

- **Adds** a shortcut for a new app and **removes** the one for an uninstalled app.
- **Renames** a shortcut when the app's name changes, and **updates** it when the icon or description changes.
- Gives two apps with the same name `Name (bundle id)`.
- Moves the shortcuts that earlier WSM versions put at the top of the Start menu into the folder.
- When the folder is renamed, empties the old folder and deletes it (and the legacy "WSM Apps" folder).
- With `start_menu_folder = ""`, puts the shortcuts back at the top level.
- Deletes Desktop icons of removed apps, or all of them when `desktop_shortcuts = false`. It never re-creates a
  Desktop icon someone deleted.

It only touches shortcuts it can prove are WSM's: the target is `wsmlaunch.exe` beside wsmd, and the only argument is a
quoted bundle id. Other programs' shortcuts, and WSM's own "macOS (full session)" entry, are never listed or changed. A
folder is removed only when it is empty. Shortcuts keep the per-app taskbar identity `WSM.App.<bundle id>`.

## Explorer: "Add to WSM" and double-click

`plan_registry` writes only under `HKCU\Software\Classes`:

- `SystemFileAssociations\.dmg|.pkg|.mpkg\shell\WSM.AddToWsm`: the "Add to WSM" verb on those files, whatever app
  owns them.
- `Directory\shell\WSM.AddToWsm` with `AppliesTo = System.ItemNameDisplay:~>".app"`: the same verb on folders whose
  name ends in `.app` (Windows sees a copied `.app` bundle as a folder).
- For each type in `open_with`, `.dmg`, `.pkg` and `.app` point to `WSM.MacDiskImage`, `WSM.MacPackage` and
  `WSM.MacAppBundle`. An extension that another program already owns is **left alone**; WSM only claims a free one or
  its own. Removing a type from `open_with` removes WSM's claim (only when it is still WSM's).

All the verbs run `wsmlaunch.exe --install "%1"`.

## "Open with WSM": what happens

1. `wsmlaunch.exe --install <file>` asks wsmd `POST /api/library/inspect {"path": ...}`.
2. wsmd hashes the file (SHA-256). **If it has seen that checksum before, it answers at once from its cache,** without
   macOS. Otherwise it starts a job: it wakes macOS and makes the file visible there. A file on a shared drive is used
   in place at `~/Windows/<drive>/...`; otherwise it is copied to `~/Library/Caches/WSM/inbox`. Then it runs
   `wsm-lib-inspect.sh inspect`:
   - **.dmg:** `hdiutil attach -readonly -nobrowse` into a private mount point, with license prompts answered. It
     lists the `.app` bundles on the image (top level and one folder down; an image without apps lists its
     packages instead), then detaches, also on error.
   - **.pkg/.mpkg:** `pkgutil --payload-files`, and from the payload each `.app`'s Info.plist.
   - **.zip/.tar(.gz):** only each app's `Contents/Info.plist` is extracted. Nothing else is unpacked.
   - For each app it records the id, name, version and an icon (Finder's rendering, `sips` to PNG). wsmd makes an
     `.ico` of each icon under `cache\inspect`.
3. wsmlaunch shows a dialog with the first app's icon, its name and version, and a line for each item:
   - "(installed)" when that version is already installed;
   - "(updates 1.1)" when it replaces an older version;
   - "(replaces 2.1)" when it replaces a newer version;
   - "(installer package)" for a package.

   If everything in the file is already installed at that version, the dialog offers **Open** first, plus **Install
   again**. Packages get a footer saying they run with administrator rights.
4. **Install** hands the file to the existing installer (`POST /api/apps/install`), with the existing progress
   dialog. The installer mounts a `.dmg`, copies the app with `ditto`, and detaches. A package goes through
   `installer -pkg` with `sudo -n`. If sudo needs a password, the install fails with a clear message instead of
   hanging. An archive is unpacked; a bundle is copied.
5. If wsmd is older than the library, or the inspect fails, wsmlaunch asks "Install it anyway?" and installs the old way.

Folders (`.app`) skip step 2: a bundle is one app.

## Updates

### Where an app's updates come from (`source`)

| Source | How it is found | Check | Apply |
|--------|-----------------|-------|-------|
| `cask:<token>` | The bundle is listed in `$(brew --prefix)/Caskroom/*/.metadata/.../Casks/*.{json,rb}` | `brew outdated --cask --greedy --verbose <token>` | `brew upgrade --cask <token>` (the app is quit first) |
| `mas:<id>` | The bundle has a `_MASReceipt`, and `mdls kMDItemAppStoreAdamID` or `mas list` gives its id | `mas outdated` | `mas upgrade <id>` |
| `sparkle:<https feed>` | `SUFeedURL` in Info.plist (https only) | The appcast: newest item that is not on a beta channel and whose `minimumSystemVersion` this Mac meets; `sparkle:version` builds are compared when both sides have one | Download over https, then the replace below |
| `url:<https>` | Set by `[apps] install` in wsm.toml or `POST /api/library/install` | Download and compare its SHA-256 with the last one opened: a changed file is offered as "a new download" | The replace below; a file that holds no newer version is remembered and not offered again |
| `builtin:` / `file:` / none | Apple's apps, or a file someone opened | Not checked | - |

Sources are found by `wsm-lib-meta.sh` the first time a check sees an app. A source given at install (`cask:`, `mas:`,
`url:`) is recorded as is.

**The replace** (`wsm-lib-update.sh`, for Sparkle and URL downloads):

1. Unpack the `.dmg`, `.zip` or `.tar`, or run the `.pkg` with `sudo -n installer`.
2. Find the app with the same bundle id.
3. Refuse it if `codesign --verify --deep --strict` fails, or if its Team ID differs from the installed one.
4. Refuse it if it is not newer.
5. Quit the app: AppleScript `quit`, then `pkill` if it is still running after 10 seconds.
6. Back up the current bundle to `~/Library/Application Support/WSM/app-backups/<id>/` (the last 2 are kept).
7. Swap the bundles through `.wsm-new` and `.wsm-old`, and restore the backup on any failure.
8. Relaunch the app if it was running.

Every step prints a `STAGE` line, and the result is `RESULT ok|nothing|fail <message>`.

### When checks run

`update_check = "daily" | "weekly" | "off"` (default daily) and `update_time = "HH:MM"` (default none):

- Without a time, a check runs whenever macOS is running and the last check is a day or a week old.
- With a time, the check does not run before that local time.
- **WSM never starts macOS for an update check.** The only exception is `start_vm = true` together with
  `update_time`, and then only within the hour after that time. A paused macOS (WSM's idle pause) counts as not
  running.
- The timer looks every 5 minutes. A manual "Check for updates now" resets the clock.

### What happens when an update is found (`update_policy`, per app or default)

- `auto`: the check applies it right away. You get a toast when it is done ("Example was updated") or when it failed;
  the old version is kept.
- `ask` (default): one toast per new version ("Example 1.3 is available"), then nothing until you choose Update in
  the Manager.
- `off`: the app is not checked.

A per-app `pin` (`version` in wsm.toml) stops updates past that version.

### History and rollback

Each update and rollback is recorded in the app's history (last 20 entries). **Go back to the previous version**
(Manager, or `POST /api/library/rollback`) quits the app and puts the newest backup back. Homebrew and App Store updates
are backed up the same way before the tool runs.

## Manager (Apps page)

- **On each tile:** a badge when an update is available, and the note "Update: 1.3".
- **Updates menu** in the header: Update all (N), Check for updates now, App settings.
- **Right-click an app:** Update to X; Updates, with Default, Update automatically, Ask before updating or Don't
  check, and where the updates come from; Go back to the previous version.
- **App settings:** the Start menu folder name, Desktop icons, Explorer's menu, which types open with WSM, and the
  update policy, frequency, time and "start macOS for the check".

## API (wsmd, 127.0.0.1:17421; refused for foreign web origins; each request on its own thread)

| Request | Body / query | Answer |
|---------|--------------|--------|
| `GET /api/library` | | `{ok, settings:{update_policy, update_check, update_time, start_vm}, last_check_ms, checking, apps:[{id, name, version, source, policy, effective_policy, pin, latest, update_available, reason, checked_ms, updatable, rollback}], updates_available}` |
| `POST /api/library/settings` | any of the four settings | `{ok, settings}`; all fields or none are applied |
| `GET` / `POST /api/settings/integration` | `{start_menu_folder, desktop_shortcuts, context_menu, open_with:[".dmg",".pkg",".app"]}` | same; a POST re-applies the registry and the Start menu |
| `POST /api/library/install` | `{source, id?, policy?, pin?}` | `{ok, job}` |
| `POST /api/library/policy` | `{id, policy: ""\|auto\|ask\|off, pin?}` | `{ok}` |
| `POST /api/library/check` | `{start_vm?: false}` | `{ok, job}`; 409 while a check runs |
| `POST /api/library/update` | `{id}` or `{all: true}` | `{ok, job}` |
| `POST /api/library/rollback` | `{id}` | `{ok, job}` |
| `GET /api/library/history?id=` | | `{ok, history:[{at_ms, action, from, to, result, message}]}` |
| `POST /api/library/inspect` | `{path}` | cached: `{ok, done:true, cached:true, sha256, kind, items:[{kind, id, name, version, path, icon}]}`; else `{ok, job}` |
| `GET /api/library/job?id=` (also `/inspect/job`, `/api/guest/config/job`) | | `{ok, done, percent, stage, error, ...result fields}` |
| `POST /api/guest/config` | `{mode: check\|apply, ops:[...], start_vm?}` | `{ok, job}`; the job's `results:[{state, message}]` (wsm.toml `[guest]`, see [wsmfile.md](wsmfile.md)) |

Jobs that use macOS run one at a time.

## Limits and risks

- **Sparkle's EdDSA signatures (`sparkle:edSignature`) are not verified.** Trust comes from HTTPS, `codesign
  --verify`, and the Team ID matching the installed app. An unsigned app can therefore only be updated from a feed
  over HTTPS, and only to a bundle that is also unsigned.
- A `.pkg` needs passwordless `sudo` for the Mac user (WSM's provisioning sets it up). Without it, installs and package
  updates fail with a message saying so.
- The `AppliesTo` condition for `.app` folders and the Explorer verbs have been checked against the documentation,
  not on a Windows machine.
- Paths under a non-ASCII WSM folder: the installer's existing ANSI limits apply (scp gets an ANSI command line).
  Files with non-ASCII names are copied under an ASCII name.
- Update toasts use the Notifications service's WSM toast, which shows one at a time (a new one replaces the last).
