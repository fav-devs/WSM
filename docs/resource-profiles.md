# Resource profiles

Optional (default **off**). WSM is a subsystem: macOS needs few resources for Mac apps in their own windows
but more for the full-screen Mac desktop. macOS has no CPU hot-unplug and no memory balloon of its own, so a runtime's
size only changes at a restart. (WSM's own balloon, [adaptive-memory.md](adaptive-memory.md), gives memory back
while macOS runs; with it, profiles matter mostly for the CPU count.) With profiles on, macOS starts **lean** and gets the **desktop** size only
when you open the Mac desktop, after asking.

Branch: `feature/resource-profiles` (off `feature/integration`).

## Settings

`runtime\config\resource-profiles.json` (written by the daemon, editable by hand while WSM is stopped):

```json
{ "enabled": false,
  "lean":    { "cpus": 3, "memory_mib": 6144 },
  "desktop": { "cpus": 5, "memory_mib": 10240 },
  "original": { "cpus": 4, "memory_mib": 5120 } }
```

- `original` appears when profiles are first turned on: the user's own `cpus =` / `memory_mib =` from
  `runtime\reims-ctl\vms\wsm-default\vm.toml`. It is restored at the first cold start after profiles are
  turned off (then forgotten). Changing the manual "Memory and CPU cores" setting while profiles are off also
  forgets it (the user took over).
- Limits, enforced when saving and again when applying (`resource_profiles.hpp`): never below **2 CPUs and
  4096 MiB**, never above **host RAM / 2** or **host logical cores - 1** (memory in 256 MiB steps). A desktop
  size smaller than the lean size is raised to the lean size. Values outside the limits are clamped (the
  response says `adjusted:true`).
- While profiles are on, the manual `POST /api/settings/resources` answers `409` and the Manager hides that row:
  the profiles decide the size.
- vm.toml is changed through `reims-ctl set` (`RuntimeHost::set_resources`), never edited by hand.

## When the size changes

Only right before a cold start (`RuntimeHost::ensure_running`, which every start path uses: Manager "Wake",
app launch, idle wake-up, boot): the daemon's start-size provider writes the lean size (or the desktop size
while a desktop restart job runs) when vm.toml differs. A paused runtime is resumed, never resized. After the
start, `runtime\config\resource-profile-active.json` records what macOS was started with. **Closing the Mac
desktop does not restart anything**; the next cold start (idle shutdown, manual shut down, boot) is lean again.
Turning profiles on or off or changing sizes while macOS runs only takes effect at its next start
(`restart_pending:true`).

## Opening the desktop with profiles on

`POST /api/desktop` (`open` or `toggle` to open):
- macOS is running with at least the desktop size: opens as before.
- macOS is running with less: **no silent restart**. `409
  {"ok":false,"error":"restart_required","profile":"desktop","from":{"name":"lean","cpus":3,"memory_mib":6144},"to":{"name":"desktop","cpus":5,"memory_mib":10240},"message":"Restart macOS with more resources? ..."}`.
- The same request with `"restart_for_profile": true` answers `202 {"ok":true,"restarting":true,...}` and a
  background job runs: **clean shutdown** (a real OS shutdown, then `reims-ctl stop`: the same path as the
  Manager's "Shut down"; it waits up to 3 minutes for QEMU to exit and **never kills**, a failure aborts with an
  error and leaves macOS as it is), rewrite vm.toml to the desktop size, start macOS, wait until it is ready
  (up to 10 minutes), open the Mac desktop. Progress: `GET /api/vm/profile` -> `transition.state` =
  `shutting_down | starting | waiting_ready | opening_desktop | idle (done) | failed` with `error`.
- macOS is off: the same job without the shutdown step (nothing to close, so no prompt).
- A second request while the job runs answers `409 profile_restart_in_progress`.

Hotkey and tray: when a restart would be needed they show a Win32 Yes/No box ("Restart macOS with more
resources? Open Mac apps will close. (6 GB, 3 CPUs -> 10 GB, 5 CPUs)"); Yes runs the job. CLI:
`wsm desktop` prints the 409 JSON and a notice and exits with code 3; `wsm desktop --restart-for-profile`
allows the restart.

## API

| | |
|---|---|
| `GET /api/vm/profile` and `GET /api/settings/resource-profiles` | `{enabled, running, active:{name,cpus,memory_mib}\|null, next_start:{...}, restart_pending, desktop_needs_restart, profiles:{lean,desktop}, host:{cpus,memory_mib,min_cpus,max_cpus,min_memory_mib,max_memory_mib}, transition:{state,error}}`. `name` is `lean`, `desktop` or `custom`. |
| `POST /api/settings/resource-profiles` | partial JSON `{enabled?, lean?:{cpus,memory_mib}, desktop?:{...}}` -> `{ok, adjusted, status}` |
| `POST /api/desktop` | gains `restart_for_profile` (bool) and the answers above |

## Manager UI

Resources > Performance -> **Resource profiles** (hidden when the daemon has no such endpoint): the toggle, two small steppers
per profile (CPU cores in steps of 1, memory in steps of 1 GB) with the PC's limits shown, plain explanation
text. Changes save after a short pause ("Saved. The new sizes apply the next time macOS starts."). The runtime
card shows **Resource profile** (`Lean · 6 GB, 3 CPUs`, or "changes at next start"). Opening the Mac desktop
when a restart is needed shows the dialog "Restart macOS with more resources? Open Mac apps will close. (6 GB,
3 CPUs -> 10 GB, 5 CPUs)" with Cancel / **Restart and open**, then a progress notice in the desktop bar. Mock
scenario `profiles` (now `tools/mock-wsmd`), screenshots in `docs/media/resource-profiles/`; the flow checks were in
`tools/ui-mock/flows.mjs`, removed with the web Manager. In the WinUI Manager: Resources > Performance, resource profiles.

## The inherited-socket bug (fixed here)

Restarting wsmd while QEMU ran left QEMU holding wsmd's WebDAV listen socket (port 17422): `reims-ctl` was
started with `bInheritHandles = TRUE`, so it, and QEMU through it, inherited every inheritable handle of wsmd.
After the restart the old QEMU still owned the port, and `wsmfs` waited 90 s per file stat. Fixed twice:
1. the WebDAV and API listen sockets (and accepted sockets) are created non-inheritable
   (`WSA_FLAG_NO_HANDLE_INHERIT`);
2. `RuntimeHost::reims` starts reims-ctl with `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` containing only its three
   standard handles (`create_owned_process_with_handles_a`).
Test: `wsm_handle_inheritance_tests` (a child started the old way sees an inheritable socket, one started with
the handle list does not; non-inheritable sockets never leak). A QEMU that is already running from before the
fix keeps its old handles until it is restarted once.

## Tests

`wsm_resource_profiles_tests` (limits, clamping, which size a start uses, original restore, JSON),
`wsm_desktop_tests` (the `restart_for_profile` field), `wsm_handle_inheritance_tests`, and the UI flows.
**Not tested**: the daemon job against a real VM (shutdown wait, vm.toml rewrite by `reims-ctl set`, start,
ready wait), the Yes/No box, the CLI against a daemon, idle-shutdown interplay.

## Live test (needs the real VM; do this on a quiet moment)

1. Close macOS cleanly first (Manager "Shut down"), then replace `wsmd.exe`, `wsm.exe` (and the Manager files if
   you want the UI) with the build from this branch and start WSM. Back up `runtime\reims-ctl\vms\wsm-default\vm.toml`.
2. Manager > Resources > Performance > Resource profiles: turn on. `resource-profiles.json` now has `enabled:true` and `original`.
   vm.toml is unchanged until the next start. `GET /api/vm/profile` shows `restart_pending` if the running size
   differs from lean.
3. Shut macOS down, open a Mac app: vm.toml now says `cpus = 3`, `memory_mib = 6144`; the runtime card shows
   "Lean". `resource-profile-active.json` says lean.
4. Open the Mac desktop: the dialog appears. Cancel: nothing happens. Again, "Restart and open": clean shutdown,
   vm.toml 5 / 10240, macOS boots, the desktop opens; the card shows "Mac desktop" sizes.
5. Close the Mac desktop: macOS keeps running (still 10 GB). Shut down, start an app: lean again.
6. Hotkey Ctrl+Alt+M while lean: the Yes/No box; `wsm desktop` exits 3; `wsm desktop --restart-for-profile`.
7. Turn profiles off, shut down, start: vm.toml is back to your original values; `original` is gone from the file.
8. The inheritance fix: restart wsmd while macOS runs, then browse a Windows drive from macOS (`~/Windows`):
   file stats must not take 90 s. (Check with `netstat -ano | findstr 17422`: only wsmd.exe may own it.)
