---
name: wsm-mac-guest
description: Rules for anything that runs inside the WSM macOS guest. Use when adding, changing, installing or running a Mac-side app, helper, daemon, LaunchAgent or script for WSM (src/wsm-guest*, src/wsm-guest-agent), or when the host (wsmd) needs to run something on the Mac.
---

# Everything on the Mac goes through `wsmg`

`wsmg` is the one guest tool (docs/guest-bundle.md). Every Mac-side app, helper or script that WSM ships is part of
the versioned guest payload and is run, installed, checked and rolled back through it. Never scatter loose files on the Mac.

## Rules
1. **No loose files.** Do not `scp` a binary or script to the Mac and run it by path. Source goes under
   `src/wsm-guest/` or `src/wsm-guest-agent/`; `scripts/build-guest-bundle.py` puts it in the payload.
2. **Compiled modules are modes of ONE executable, `wsm-agent`**, never new executables. macOS TCC grants (Screen
   Recording, Accessibility, Post Event, Full Disk Access) belong to one signed executable (path + designated
   requirement), so every compiled WSM module that may need a permission lives in `~/bin/wsm-agent` (signed
   `com.wsm.agent`), and the owner grants each permission once. To add a module: write it as `int <mode>_main(int argc,
   const char **argv)` (no `main`), add a row to `kModes` + the dispatch in `src/wsm-guest-agent/wsm_agent_main.m`, add its
   sources to the `wsm-agent` compile line in `src/wsm-guest-agent/build-all.sh`, give it a `wsmg <subcommand>` that execs
   `agent_run <mode> ...` (`wsmg agent <mode>` works at once), document it in the modes table of docs/guest-bundle.md.
   A LaunchAgent or daemon runs `~/bin/wsm-agent <mode> ...` ITSELF: a script that execs it does not carry the grants
   (TCC checks the real executable). The old names (`wsm_winshot`, `wsm_apps`, `wsm_notify`, `wsm_netwatch`, `wsm-winbus`,
   `wsm-guest-agent`) are forwarding shims for people and older callers only. `grants/grants.conf` stays one client.
   Genuinely separate programs are the exception (wsm-memd: root daemon with its own core; `.app` bundles), and only for
   code that needs no TCC grant; say why in the commit.
3. **Entry point = a `wsmg` subcommand** (`wsmg netwatch`, `wsmg winshot`, ...): add the case in the dispatcher, the line in
   `usage()`, and the legacy shim mapping in `build-guest-bundle.py` only if an old file name must keep working.
   The subcommand execs the mode through `agent_run` (published `~/bin/wsm-agent`).
   Privilege lives in the subcommand (`netwatch` does `sudo -n` itself), not in the host's command string.
4. **The host calls `~/bin/wsmg <subcommand>`** (or `wsmg` over `guest_exec`), never a path inside the payload or a bare
   binary. A fallback to the old path is acceptable only while an older payload may still be installed.
5. **Long-running Mac jobs report to the host by pushing**: one SSH connection, one line per change, exit when stdin
   closes (see `wsmg netwatch`). No timers or polling on either side. The daemon turns those lines into `/api/events`.
6. **Install and upgrade only via `wsmg install`** (atomic, rolls back). Check with `wsmg doctor`. Hand edits on the Mac
   are for experiments and must be reproduced in the repo before they count.
7. **Mac-local ports** (dev tools listening on localhost) are not per-tool business: `wsmg netwatch` reports them and wsmd
   tunnels them to the PC (docs/networking.md, "Loopback ports"). Do not add per-app forwards for them.

## Checklist for a new Mac-side piece
- source in the repo, a mode of `wsm-agent` (built by `build-all.sh`, published as `~/bin/wsm-agent`; `wsmg doctor` checks it)
- a `wsmg <subcommand>` and a line in `wsmg help`
- docs: a row in the commands table of docs/guest-bundle.md
- tests: `tests/guest/test-wsmg.sh` (POSIX sh, mock tools in `tests/guest/mock-wsmg/`)
- host side calls it through `wsmg`; state it pushes goes to `/api/events`
