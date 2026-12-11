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
2. **Compiled helpers** are built by `src/wsm-guest-agent/build-all.sh` (add a `want <name>` block, sign with the stable
   `com.wsm.<name>` identifier), listed in `published_list` in `src/wsm-guest/wsmg/wsmg` (TCC keys grants on the real path,
   so they are published at stable paths such as `~/bin/<name>`), and added to the `wsmg doctor` build check.
3. **Entry point = a `wsmg` subcommand** (`wsmg netwatch`, `wsmg winshot`, ...): add the case in the dispatcher, the line in
   `usage()`, and the legacy shim mapping in `build-guest-bundle.py` only if an old file name must keep working.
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
- source in the repo, built by `build-all.sh`, in `published_list`, in `wsmg doctor`
- a `wsmg <subcommand>` and a line in `wsmg help`
- docs: a row in the commands table of docs/guest-bundle.md
- tests: `tests/guest/test-wsmg.sh` (POSIX sh, mock tools in `tests/guest/mock-wsmg/`)
- host side calls it through `wsmg`; state it pushes goes to `/api/events`
