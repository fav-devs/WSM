# Mock wsmd

Development only. It is not part of the build and `build-release.ps1` does not copy it.

A stand-in for the daemon's HTTP API (`/api/*`) with canned scenarios, so the WSM Manager (WinUI 3,
`src/wsm-manager-winui`) can be opened and looked at page by page on a PC without a macOS runtime. Response
shapes follow the handlers in `src/wsm-runtime/src/wsmd.cpp`. It was the backend of the old web Manager's
browser tests; those tests went away with the web Manager.

The Manager always talks to `127.0.0.1:17421`, so stop the real wsmd first (tray > Quit), then:

```
node tools/mock-wsmd/server.mjs 17421
curl "http://127.0.0.1:17421/mock?scenario=ready"     # choose a state; any request with ?scenario= does it
```

The mock takes any API token, or none, and serves `GET /api/events` like wsmd (a `state` event when the scenario's
state changes, a `ping` every 2 s), so the Manager runs on its event stream here too.

or let the smoke script do both and screenshot every page:

```
pwsh scripts/smoke-winui.ps1 -Mock ready
```

| Scenario | State |
|---|---|
| `ready` | runtime up, six apps, two open |
| `ready-empty`, `paused`, `stopped`, `waking`, `crashed`, `attention` | library states |
| `app-installing` | app install in progress |
| `fresh` | no runtime: the setup wizard |
| `installing` | setup running; `&p=35` pins a percent, `&speed=60` runs faster than real time |
| `setup-failed`, `setup-done` | wizard end states |
| `offline` | every API call drops the connection |
| `desktop`, `no-desktop`, `profiles`, `session` | Mac desktop open; no desktop API; resource profiles on; full session (`&signin=auto`, `&fail=1`) |
| `snapshots`, `snapshots-running`, `snapshots-lowspace` | Snapshots page states |

Network: `&net=bridged` (LAN address chosen, Wi-Fi), `&npcap=1` (Npcap present), `&adapter=none`,
`&applied=nat` (running Mac still on NAT: shows the restart notice), `&fwd=1` (sample forwards),
`&netfail=1` (connection test fails).

Extras: `&plan=hdd,lowspace,whpx,arm,reuse` varies the setup Review step. Settings changes (toggles,
resources) persist in memory until the server restarts. The runtime and full-session passwords are not
mocked: the Manager reads them through `wsm_manager_bridge.dll`, never over HTTP.
