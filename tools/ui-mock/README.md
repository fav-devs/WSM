# WSM UI mock harness

Development only. It is not part of the build and `build-release.ps1` does not copy it.

It serves `src/wsm-manager` the way `wsmd` does (`/`, `/setup`, `/ui/*`) and stubs the
daemon API and `window.chrome.webview` with canned data. The stub script is injected by
the mock server into HTML responses; nothing in `src/wsm-manager` references it.
Response shapes follow the handlers in `src/wsm-runtime/src/wsmd.cpp`.

```
node tools/ui-mock/server.mjs [port]      # default 17500
```

Open `http://127.0.0.1:17500/mock` for the scenario list. A scenario is selected with
`?scenario=<name>` on any page load and stays active for the API until changed.

| Scenario | State |
|---|---|
| `ready` | runtime up, six apps, two open |
| `ready-empty`, `paused`, `stopped`, `waking`, `crashed`, `attention` | library states |
| `app-installing` | app install in progress |
| `fresh` | no runtime; walk `/setup` |
| `installing` | setup running; `&p=35` pins a percent, `&speed=60` runs faster than real time |
| `setup-failed`, `setup-done` | wizard end states |
| `offline` | every API call drops the connection |

Network (Settings > Network): `&net=bridged` (LAN address chosen, Wi-Fi), `&npcap=1` (Npcap present), `&adapter=none`, `&applied=nat` (running Mac still on NAT: shows the restart notice), `&fwd=1` (sample forwards), `&netfail=1` (connection test fails). The mock's adapters are this PC's.

Extras: `&plan=hdd,lowspace,whpx,arm,reuse` varies the Review step; `&pwfail=1` makes the
password bridge fail. Settings changes (toggles, resources, password) persist in memory
until the server restarts.

Tools (need Edge or Chrome; the mock must be running):

```
node tools/ui-mock/shots.mjs [outDir] [nameFilter]   # screenshots, light and dark
AUDIT=only node tools/ui-mock/shots.mjs x            # contrast, overflow, names, alt; no images
SIZES=900x600 SCHEMES=dark node tools/ui-mock/shots.mjs out library-ready
EMU='[{"name":"forced-colors","value":"active"}]' node tools/ui-mock/shots.mjs out
node tools/ui-mock/flows.mjs                         # behaviour checks: wizard, outage recovery, settings, bridge
node tools/ui-mock/flows-snapshots.mjs               # Snapshots & backups: create, restore, delete, clone, low space, running Mac
```

Restart the server before `flows.mjs` so persisted toggles start clean.
