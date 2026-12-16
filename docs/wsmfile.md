# Wsmfile: `wsm.toml`

One file that says how WSM is set up on a PC: the Mac's size and display, which Mac apps are installed and how they
update, links, notifications, shortcuts, files, networking, the Start menu, what runs inside macOS at provisioning,
and restore points. It is the single pathway for customizing the macOS subsystem from Windows: the Manager's pages
and the `wsm` verbs still work, and `wsm config export` writes what they set back into a file.

```
wsm config init                 write a commented starting file (changes nothing when applied)
wsm config validate [file]      check it: errors and warnings with file:line:column
wsm config show [file]          the merged result after [include] layering, as WSM reads it
wsm config diff [file]          what apply would change, one line per setting
wsm config apply [file] [--dry-run] [--no-rollback]
wsm config export [file]        write WSM's current settings as wsm.toml (stdout without a file)
wsm config rollback             undo the last apply (from its journal)
```

The default file is `<WSM folder>\runtime\config\wsm.toml` (`%LOCALAPPDATA%\WSM` unless you moved WSM's storage;
`wsm config path` prints it), next to WSM's other settings files. The
Manager's **Configuration** page edits that file. Editors with TOML + JSON Schema support (VS Code with *Even Better
TOML*, any Taplo-based editor) get completion and checks from [`wsmfile.schema.json`](wsmfile.schema.json): put
`#:schema https://raw.githubusercontent.com/fav-devs/WSM/main/docs/wsmfile.schema.json` on the first line, or map
`wsm.toml` to the schema in the editor's settings.

## Rules

- **Every key is optional.** A key you don't write is not managed: `apply` never touches it. Deleting a key from the
  file does not reset the setting; it only stops managing it.
- **Idempotent.** `apply` reads what WSM has now (the same GET endpoints the Manager reads), compares, and calls only
  the endpoints whose value differs. A second `apply` does nothing. `diff` shows the same plan without changing anything.
- **No new logic.** Each key is set by the daemon endpoint the Manager already uses (table below). Validation in
  `wsm.toml` repeats the endpoints' rules so mistakes are reported with a line number before anything is changed; the
  endpoint still has the last word (for example it limits sizes to what the PC has).
- **Secrets never go in the file.** A key whose name contains `password`, `secret`, `token`, `api_key`,
  `private_key`, `passphrase` or `credential`, or any value holding a PEM private key, is an error. Runtime and
  full-session passwords stay in WSM's protected store (`wsm_manager_bridge.dll`, never the HTTP API).
- **Unknown keys are errors**, with a suggestion: `vm.cpu: unknown key; did you mean 'vm.cpus'?`.
- **`schema_version = 1`** on the first line. A file for a newer schema is refused; a missing version is a warning.
- **Restart-bound settings** (CPU, memory, GPU, extra Mac displays, network mode, microphone) are stored at once and used
  at the next start of macOS; `diff` marks them `[next macOS start]`. WSM never restarts macOS for `apply`.
- **macOS off.** Steps that need macOS running (`files.mac_files = true`, `[guest]`) are shown as `(later)` and
  skipped; apply again while it runs, or set `guest.start_vm = true`. App installs do start macOS, as installing from
  the Manager does.

## Apply, journal and rollback

`apply` writes a journal (`runtime\config\wsmfile-journal.json`) before the first call and after every step: each
step's call, the call that puts the previous value back (read just before), and its status. When a step fails, the
steps already done are undone newest first and the rest are skipped (`--no-rollback` keeps them).
`wsm config rollback` undoes the last journal's completed steps the same way, also after a crash or power cut. An
apply that has nothing to do leaves the journal alone, so the last real change stays the one a rollback undoes.

Steps that cannot be undone are marked `[no undo]` in `diff`: removing an app (`remove_unlisted`), and everything in
`[guest]` (an installed formula or a written preference is left as it is). An app installed by `apply` is removed
again by a rollback. A failed rollback step is reported, never hidden.

## Layering: `[include]`

```toml
[include]
files = ['%ProgramData%\WSM\wsm.toml']   # machine file: under this one
required = false                          # a missing file is a warning, not an error (default true)
```

Included files are read first (in order), this file last. Tables merge key by key; a value, an array or an array of
tables from the upper file replaces the lower one entirely (so `links.rules` in your file replaces the machine
file's rules). Paths are relative to the including file; `%NAME%` expands environment variables. Includes nest up to 4
deep; a file that includes itself is an error. Errors point into the file they are in.

## Keys and the endpoints that set them

| Key | Values | Set by (wsmd) | Read from |
|---|---|---|---|
| `vm.cpus`, `vm.memory_mib` | 2..64, 4096.. MiB (multiples of 256); together | `POST /api/settings/resources` `"<cpus> <MiB>"` | `GET /api/settings/resources` |
| `vm.gpu` | `"auto"` or `"vendor:device"` | `POST /api/settings/gpu` | `GET /api/settings/gpu` |
| `vm.auto_start` | bool | `POST /api/settings/auto-start` `on`/`off` | same, GET |
| `vm.idle_shutdown` | bool | `POST /api/settings/idle-shutdown` | same, GET |
| `vm.audio_input` | bool | `POST /api/settings/audio-input` | same, GET |
| `vm.display.ui_scale` | `"auto"`, 100..300 step 25 | `POST /api/settings/ui-scale` | same, GET (`setting`) |
| `vm.display.extra.mode`, `.count`, `.main_monitor`, `.monitor_1`/`.monitor_2`, `.size_1`/`.size_2` | `off`/`auto`/`on`, 1..2, monitor index, `"auto"` or `"1920x1080"` | `POST /api/settings/second-display` (restart-bound, see [multi-display.md](multi-display.md)) | same, GET (`settings`) |
| `resources.host_usage` | `balanced` `low` `unlimited` | `POST /api/settings/host-usage` | same, GET (`mode`) |
| `resources.profiles.enabled`, `.lean`, `.desktop` | bool, `{ cpus, memory_mib }` | `POST /api/settings/resource-profiles` (changed fields) | same, GET |
| `apps.update_policy`, `update_check`, `update_time`, `start_vm_for_updates` | see [app-library.md](app-library.md) | `POST /api/library/settings` | `GET /api/library` |
| `apps.install[]` `id`, `source`, `version`, `update` | sources: `cask:`, `mas:`, `url:https://`, `file:`, `builtin:` | missing app: `POST /api/library/install` (job, polled at `GET /api/library/job`); policy/pin: `POST /api/library/policy` | `GET /api/library` |
| `apps.remove_unlisted` | bool (Apple's apps are never removed) | `POST /api/apps/remove` | `GET /api/library` |
| `links.mac_to_windows`, `default`, `ask_first`, `rules[]` (`match`, `target`) | same shape as `link-rules.json` | `POST /api/settings/links` (changed fields) | same, GET |
| `notifications.enabled`, `respect_focus_assist`, `show_body`, `rate_per_minute`, `rate_per_app_per_minute`, `apps[]` (`bundle`, `mode`) | | `POST /api/settings/notifications` (changed fields) | same, GET |
| `hotkeys.show-hide`, `launcher`, `pause-resume`, `desktop` | `"Ctrl+Alt+H"`, `""` off, `"default"` | `POST /api/settings/hotkeys` `{action, chord}` per action | same, GET |
| `files.windows_drives` | bool | `POST /api/share` `on`/`off` | `GET /api/share` |
| `files.mac_files` | bool (start needs macOS running) | `POST /api/files/start` / `stop` | `GET /api/files/status` (`running`) |
| `network.mode`, `adapter` | `nat` `bridged`; adapter name or id | `POST /api/net/mode` | `GET /api/net/status` |
| `network.forward[]` `host`, `guest`, `proto`, `bind`, `label`; `network.prune_forwards` | | `POST /api/net/forward`, `/api/net/forward/remove` | `GET /api/net/status` (`forwards`) |
| `integration.start_menu_folder`, `desktop_shortcuts`, `context_menu`, `open_with` | see [app-library.md](app-library.md) | `POST /api/settings/integration` | same, GET |
| `guest.*` | see below | `POST /api/guest/config` `{mode:"apply", ops}` (job: `GET /api/guest/config/job`) | `POST /api/guest/config` `{mode:"check"}` |
| `shell.iconic_thumbnails` | bool | `POST /api/settings/iconic-thumbnails` | same, GET |
| `shell.sharper_scaling` | bool | `POST /api/settings/native-resample` | same, GET |
| `shell.full_session_shortcut` | bool | `POST /api/session/shortcut` | `GET /api/session` (`shortcut`) |
| `windows.canvas`, `windows.canvas_source` | `off` `auto` `on` (default `auto`); `auto` `vnc` `screendump` | `POST /api/settings/canvas-display` `{mode, source}` (changed fields; at once, the VNC source after the next macOS start) | same, GET (`settings`) |
| `snapshots.keep_auto_points`, `reserve_gb`, `before_wsm_update`, `before_repair`, `safety_before_restore` | -1..50, GB, bools | `POST /api/snapshots` `{action:"settings", max_auto, reserve_gb, auto_update, auto_repair, safety_before_restore}` | `GET /api/snapshots` (`settings`) |
| `devices.bus`, `wifi_status`, `audio.enabled`, `audio.output`, `audio.input`, `camera.mode`, `camera.device`, `camera.transfer` | bools; device names or `"default"` (`audio.input` also `"off"`); `off` `uvc` `extension`; `iso` `bulk` | `POST /api/settings/devices` (changed fields; next macOS start) | `GET /api/settings/devices` |
| `devices.input.enabled`, `devices.input.rules[]` (`match`, `forward`) | bool; `keyboard` `mouse` `gamepad` `*` `vvvv:pppp` `xinput:N` `path:...`; `off` `focused` `always` | `POST /api/settings/devices` `{input:{...}}` (at once) | same, GET (`input`) |
| `devices.usb.remember[]` (`device`, `choice`) | `vvvv:pppp`, `vvvv:pppp/serial`, `vvvv:pppp@port`; `ask` `mac` `windows` | `POST /api/settings/devices` `{usb_remember:[...]}` (replaces the list; at once) | same, GET (`usb_remember`) |
| `memory.adaptive`, `memory.limit_mib`, `memory.release` | bool (default true); 0 or 2048.. MiB; `auto` `trim` `trim-reset` `off` | `POST /api/settings/memory` (changed fields; `release` at the next macOS start) | same, GET |

`vm.cpus` / `vm.memory_mib` cannot be combined with `resources.profiles.enabled = true` (the daemon refuses a fixed
size while profiles are on); when a file turns profiles off and sets a size, profiles are turned off first.
Hotkey swaps (`show-hide` and `pause-resume` trading chords) free the chord first, so the daemon never sees a clash.
A forward whose PC port exists with another Mac port is removed and added again; forwards that are not listed are only
removed with `prune_forwards = true`.

`[shell]` has no tray options yet: the tray menu has no settings of its own in this version.

<a id="devices"></a>
`[devices]` (virtual devices for the Mac, [virtual-devices.md](virtual-devices.md)) is applied in up to three steps:
the QEMU-level settings (`bus`, `wifi_status`, `audio`, `camera`; the plan says "takes effect at the next macOS
start"), then `input`, then `usb.remember`, which apply at once. `usb.remember` is compared as a set and *replaces*
WSM's remembered USB choices; a `choice = "ask"` entry is the same as leaving the device out. Device names are the
Windows friendly names the Manager's Devices section (Devices & Notifications) shows; a name that is not found falls back to the Windows default
device (wsmd logs it). A warning is given when `vm.audio_input = true` and the WSM Microphone is on too (the Mac would
see two microphones). Everything is off by default, and a device the installed QEMU was not built with is left out
at start (wsmd logs it) instead of stopping macOS.

```toml
[devices.audio]
enabled = true
input = "off"                    # speakers only

[devices.camera]
mode = "uvc"                     # a USB webcam macOS drives itself
device = "Integrated Camera"

[devices.input]
enabled = true
rules = [ { match = "gamepad", forward = "focused" } ]

[[devices.usb.remember]]
device = "0a12:0001@1-4"         # `wsm usb devices` shows the key
choice = "mac"
```

<a id="memory"></a>
`[memory]` is adaptive memory ([adaptive-memory.md](adaptive-memory.md)). It is on by default: macOS keeps what it uses
plus headroom and gives the rest back to Windows. `adaptive` and `limit_mib` apply at once. `release` is the QEMU
device's `balloon=` and applies at the next macOS start (the plan says so). `auto` means `trim-reset` on WSM's
shared-section RAM and `discard` on private RAM. If WSM turns `release` off by itself (QEMU reported a balloon error, or
the bus never opened), `wsm memory status` says why, and applying the file again with `release = "auto"` retries.

```toml
[memory]
adaptive = true
limit_mib = 8192                 # macOS may use at most 8 GB (0 = no limit)
release = "auto"                 # off: macOS gives memory back, Windows keeps it
```

## `[guest]`: inside macOS

Applied by `src/wsm-guest/agent/wsm-guest-config.sh` as the Mac user (`sudo -n` only where macOS requires root), one
line per item, each one checked first and skipped when it is already in place, so it is safe on every apply:

| Key | What it does | Check |
|---|---|---|
| `guest.command_line_tools` | installs the Xcode Command Line Tools through `softwareupdate` (no dialog) | `xcode-select -p` |
| `guest.homebrew` | installs Homebrew non-interactively (implied by `brew`) | `brew` found |
| `guest.brew` | `brew install <formula>` for each | `brew list --formula` |
| `guest.defaults[]` `domain`, `key`, `value`, `type`, `current_host` | `defaults [-currentHost] write <domain> <key> -<type> <value>` | `defaults read` equals the value |
| `guest.launch_agents[]` `label`, `program`, `run_at_load`, `keep_alive` | writes `~/Library/LaunchAgents/<label>.plist` and loads it | the plist has the same content |
| `guest.scripts[]` `name`, `run`, `shell` | runs the text with `zsh`; `run = "once"` again only when the text changes | marker `~/Library/Application Support/WSM/provision/<name>.<sha256>` |
| `guest.start_vm` | lets `apply` start macOS for this section | |

Text fields cross to the Mac base64-encoded and are only ever passed as arguments, never pasted into a command line.
Domains, keys and labels are limited to letters, digits, `.`, `-`, `_` (and spaces for defaults). Labels `com.wsm.*`
and `com.apple.*` are reserved. Scripts are your own code: they run with your Mac account's rights.

## Daemon API

All on 127.0.0.1:17421, JSON. These requests are served on their own thread (they call the endpoints above on the
same daemon), so the rest of the API keeps answering while an apply runs; one apply runs at a time.

- `POST /api/config/validate` `{text, path?}` (or the TOML text as the body) -> `{ok, valid, diagnostics:[{severity, file, main, line, col, path, message, text}]}`
- `POST /api/config/diff` -> `{ok, diagnostics, plan:{steps:[{key, summary, call, undoable, restart_needed, deferred}], notes, changes, restart_needed}, text}`
- `POST /api/config/apply` `{text, dry_run?, rollback_on_error? (true), save?}` -> `{ok, rolled_back, error, steps:[{key, summary, status, message}], restart_needed, plan}`; `save:true` writes the text to `runtime\config\wsm.toml` after a successful apply (the Manager does this)
- `GET /api/config/export` -> `{ok, text}`; `GET /api/config/current` -> `{path, exists, text}`; `GET /api/config/template` -> `{ok, text}` (what `wsm config init` writes)
- `POST /api/config/rollback`, `GET /api/config/journal`

Without `text`, the saved `runtime\config\wsm.toml` is used. `path` only sets where relative includes are looked up.

## Example

```toml
schema_version = 1

[vm]
cpus = 6
memory_mib = 12288

[apps]
update_policy = "ask"
[[apps.install]]
id = "org.mozilla.firefox"
source = "cask:firefox"
update = "auto"

[links]
rules = [ { match = "github.com", target = "mac" } ]

[network]
[[network.forward]]
host = 8080
guest = 80

[guest]
brew = ["git", "jq"]
[[guest.defaults]]
domain = "com.apple.dock"
key = "autohide"
value = true
```

More in `tests/fixtures/wsmfile/valid/` (every key is used in `full.toml`) and, for the error messages,
`tests/fixtures/wsmfile/invalid/`.

## Implementation

- `src/wsm-runtime/include/wsm/wsmfile/toml.hpp`: the TOML reader. Written for WSM rather than vendored: about 500
  lines, no dependencies, keeps line and column for every key and value, refuses what wsm.toml never needs (dates and
  times) with a clear message. toml++ (MIT) and toml11 (MIT) would have been licence-compatible; they were not used
  because they are 10-17k lines for features this file doesn't use, and their error positions would still have to be
  mapped onto the validator's messages.
- `wsmfile/model.hpp`: typed model, validator, `[include]` layering (`known_keys()` is checked against the schema
  and this page by the tests).
- `wsmfile/plan.hpp`: reading the live state, the diff, the endpoint mapping, export.
- `wsmfile/engine.hpp`: apply, journal, rollback, the `/api/config` handler. Pure code; wsmd and the CLI pass in the
  HTTP call, file access and the clock.
- `src/wsm-runtime/src/wsmfile_service.cpp`: wsmd's side (its own thread, a loopback HTTP client, files).
- `src/wsm-runtime/src/wsm_config_cli.hpp`: `wsm config ...`.
- Tests: `tests/wsm_wsmfile_tests.cpp` (runs on Linux: TOML, 50+ fixtures, layering, a fake wsmd for apply,
  idempotence, rollback, export round trip, schema and docs coverage).
