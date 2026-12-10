# Adaptive memory: macOS holds what it uses, Windows gets the rest

Status: **written and tested on Linux only** (branch `feature/adaptive-memory`). The policy, the daemon loop, the
Windows-side report and `wsmg memory` have tests. The kext and the daemon's macOS file pass a syntax check against the
macOS 15.5 SDK. The QEMU part has not been compiled against QEMU. There was no Mac and no Windows PC to run anything
on. **The first thing to run is [`tools/whp-memprobe`](../tools/whp-memprobe/README.md) on the PC** (see
[First runs](#first-runs)).

## The problem

With `memory_mib = 10240`, QEMU holds 10 GB the whole time, even when macOS uses 2 GB. There are two reasons:

1. **QEMU on Windows can never give memory back.** It allocates guest RAM with
   `VirtualAlloc(MEM_COMMIT)` (`util/oslib-win32.c`), so the full 10 GB is charged up front. Pages become real on the
   guest's first touch. QEMU's only way to give pages back is `ram_block_discard_range`, and on Windows that is
   `-ENOSYS` ("MADVISE not available"). So even a working virtio-balloon frees nothing on Windows.
2. **macOS never says a page is free.** It fills free RAM with file cache, and a page it stops using is still a page
   QEMU touched. Seen from Windows, the VM only ever grows towards its full size.

"macOS doesn't support removing RAM while it runs" is true only for ACPI memory hot-unplug. A **balloon** takes RAM away
from a running OS another way: a driver inside it allocates memory and hands those pages to the host. macOS never
shipped such a driver for this kind of VM, so we write our own. This is the same kind of work as the native storage
kext.

## The rule (the owner's)

> If the Mac is using 2 GB, Windows gives it 3 GB. If it grows to 3 GB, give it 4 GB.
> When a build starts to use a lot of RAM, give it more. Opening Xcode by mistake must not jump to the maximum.

```
used      = app memory + wired (without the balloon) + compressed      (Activity Monitor's "Memory Used")
allowance = what macOS may use = RAM it booted with - balloon
target    = used + headroom (1 GB by default)
```

- **The file cache is not counted.** macOS fills any free RAM with it and drops it the moment something else needs
  the page. Counting it would make "used" always equal "everything".
- **Grow at once, following the use.** As soon as used + headroom is above the allowance, the allowance goes to used +
  headroom (in 64 MB steps), within a second. A build that climbs from 2 to 7 GB gets 3, 3.2, 3.4, ... 8 GB on the way.
  It does not get 10 GB at the first sign of load.
- **One more headroom on real shortage only.** "Real" means macOS says so (memory pressure warn/critical), or it
  compresses or swaps faster than 10 MB/s (it always compresses a little in the background). A fast burst, for
  example a linker taking 1.5 GB in a second, gets an extra step at once.
- **Shrink slowly.** Only after the surplus has lasted 60 s, never within 60 s of a grow or a shortage, and at most
  256 MB per second. So the next step of a build that pauses finds its memory still there. Hysteresis: a surplus under
  256 MB is ignored, but once a shrink starts it goes all the way to the target.
- **Opening a big app by mistake** raises the allowance by what that app really uses (say 700 MB), and that goes back
  a minute after it is closed.
- **Limits.** Never below the floor (2 GB by default) and never above what macOS booted with. A limit set on the
  Windows side is honoured unless macOS needs more: it never gets less than used + a quarter of the headroom.
  "The PC is low on memory" (less than 1.5 GB or a tenth of its RAM available) removes the 60 s wait and shrinks 4×
  faster.

All of this is [`wsm_mem_policy.c`](../src/wsm-guest-agent/memory/wsm_mem_policy.c): pure C, a decision per sample.
Its tests run it against a model of macOS's memory manager (apps, compressor, file cache, wired)
([`tests/memory`](../tests/memory)). They cover:

- idle settles at use + headroom;
- the floor;
- a build ramp that never compresses;
- a 1.5 GB burst;
- a slow shrink after a build;
- an app opened by mistake;
- 30 minutes of ±200 MB noise with no pumping;
- pressure and compression signals;
- the ceiling and the host limit;
- 100,000 random samples that never break the floor or the ceiling.

## The pieces

```
 macOS                                                       Windows
 ┌───────────────────────────────┐                           ┌─────────────────────────────────────┐
 │ wsm-memd (root LaunchDaemon,  │ once a second             │ QEMU wsm-bus-pci (device version 2) │
 │ installed by `wsmg memory`)   │                           │  BAL_LIST/BAL_CMD: drops the Windows│
 │  host_statistics64 + pressure │                           │  memory behind the listed pages     │
 │  policy -> balloon target     │                           │  (DiscardVirtualMemory)             │
 │        │ IOKit user client    │                           └──────────────▲──────────────────────┘
 │ ┌──────▼──────────────────────┐   page list (MMIO + DMA)                 │
 │ │ WsmBus.kext: WsmBusBalloon  ├──────────────────────────────────────────┘
 │ │  wired 2 MB chunks          │   report in the bus header (shared memory, no exits)
 │ │  owner/watchdog safety      ├────────────────────────────► wsmd DeviceHost: Mac's numbers in,
 │ └─────────────────────────────┘◄──────────────────────────── PC's free memory / limit / off out
 └───────────────────────────────┘                             GET/POST /api/settings/memory, /api/vm/status
```

### WsmBus.kext: the balloon ([`WsmBusBalloon.cpp`](../src/wsm-guest-agent/bus/kext/WsmBusBalloon.cpp))

- **Inflate** allocates a wired 2 MB `IOBufferMemoryDescriptor`. macOS first has to find 2 MB of free pages, evicting
  file cache (or, if the daemon got it wrong, compressing). Those pages are now nobody's in macOS. Their guest-physical
  runs go into a one-page list, which is handed to QEMU with `RELEASE`.
- **Deflate** `RECLAIM`s a chunk's pages first. Only when QEMU says they are usable again does the kext free them to
  macOS. In `decommit` mode Windows can refuse when it is out of commit; the chunk then stays in the balloon and macOS
  never sees a page with no memory behind it.
- **It never decides.** wsm-memd says how big the balloon should be. The kext only enforces what keeps macOS alive
  whatever the daemon does:
  - never more than RAM - 1 GB;
  - user-client calls are admin only;
  - one owner;
  - **everything goes back when the owner closes, crashes, or says nothing for 30 s** (watchdog);
  - everything goes back when the kext stops.
- Its own lock, not the bus work loop, so audio and input keep running while an inflate waits for memory.
- `ioreg -c WsmBusPCI` shows `WsmBusBalloonBytes`, `WsmBusBalloonReleased`, `WsmBusBalloonCaps` and `WsmBusBalloonMax`.

### QEMU: dropping the memory ([`wsm-bus-pci.c`](../packaging/qemu/wsm-bus/wsm-bus-pci.c))

This has to live in QEMU, not in wsmd: only QEMU's own process can drop QEMU's memory.

- Device version 2 adds the `BAL_*` registers ([`wsm_bus_proto.h`](../src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h)).
  The guest writes the list's address and then a command with a count. QEMU reads the list by DMA and, for each run:
  - checks that it is page aligned, entirely inside the machine's RAM backend, and not ROM, MMIO, or this device's own
    BAR. A hostile guest can only drop its own RAM.
  - releases it according to `balloon=`:

| `balloon=` | RELEASE | RECLAIM | Frees |
|---|---|---|---|
| `discard` (default) | `DiscardVirtualMemory`; falls back to `reset` | nothing (the next touch gets a page back) | working set |
| `reset` | `VirtualAlloc(MEM_RESET)` + `VirtualUnlock` | nothing | working set |
| `decommit` | `VirtualFree(MEM_DECOMMIT)` | `VirtualAlloc(MEM_COMMIT)`, may fail | working set and commit charge |
| `off` | counted only | | nothing (for comparison) |

- A bitmap of released pages makes the commands idempotent and gives `BAL_PAGES`. A VM reset gives everything back
  (in `decommit` mode it re-commits the whole RAM, and aborts if Windows cannot, rather than run a guest with holes).
- If something in the VM disables RAM discard (VFIO), the mode falls back to `off`.
- `BAL_NS` totals the time spent in these calls.

**What is not known yet:** whether WHPX tolerates guest RAM being discarded or decommitted while it is mapped into the
partition. The WHP documentation says the memory is ordinary, unpinned process memory
(`WHvMapGpaRange`: "sets a region in the caller's process as the backing memory"; pinning is an explicit
`WHvAdviseGpaRange` call that QEMU does not make). That suggests it works, but it does not say so.
`tools/whp-memprobe` tests exactly this, before anything else.

### wsm-memd: the policy in the Mac ([`wsm_memd_mac.c`](../src/wsm-guest-agent/memory/wsm_memd_mac.c))

Part of the guest payload, built by `build-all.sh`, installed and driven by `wsmg`. Once a second it:

1. reads `host_statistics64(HOST_VM_INFO64)`, `hw.memsize` and `kern.memorystatus_vm_pressure_level`;
2. adds the PC's side from the bus header (limit, "PC is low", "off");
3. asks the policy;
4. moves the balloon (grow: all at once; shrink: at most 256 MB);
5. writes the report for Windows and a status file.

- On SIGTERM it gives everything back. A crash is covered by the kext.
- `--dry-run` takes nothing (a pretend balloon). It needs neither root nor the kext, and shows what it would do on any
  Mac.
- The loop itself is [`wsm_memd_core.c`](../src/wsm-guest-agent/memory/wsm_memd_core.c), tested with a fake kext.

```bash
wsmg memory enable
```

Copies the daemon to `/Library/Application Support/WSM/` and loads the root LaunchDaemon `com.wsm.memd`. Needs
passwordless sudo, like `session-menu`.

```bash
wsmg memory status
```

Shows what macOS uses, what it may use, what went back and the last decision. Add `--json` for the raw status.

```bash
wsmg memory set headroom_mib 1536
```

Also `floor_mib`, `ceiling_mib`, `shrink_after_s`, `enabled` and the rest. Settings live in
`/Library/Application Support/WSM/memory.conf` and are reloaded with SIGHUP.

```bash
wsmg memory dry-run
```

Shows what it would do on this Mac, taking nothing.

The other subcommands are `wsmg memory sample` (one reading), `wsmg memory config` and `wsmg memory disable` (gives
everything back and removes the daemon; `wsmg uninstall` does that too).

### Windows: the report ([`meminfo.hpp`](../src/wsm-runtime/include/wsm/bus/meminfo.hpp))

Two seqlocked blocks in the bus header's reserved bytes (offset 2048), which the host's format does not clear:

- **guest block:** written by the kext from wsm-memd's report. It holds total, used, allowance, target, balloon,
  released by Windows, file cache, compressed, pressure, the last decision and its reason, and an update stamp.
- **host block:** written by wsmd once a second. It holds the PC's total and available memory, the user's limit, and
  the flags "PC is low" and "adaptive memory off".

wsmd's DeviceHost does this in the bus thread. The live state is served by:

- `GET /api/settings/memory`: `{"ok":true,"adaptive":true,"limit_mib":0,"state":{...}}`;
- `POST /api/settings/memory`: `{"adaptive":false}` / `{"limit_mib":6144}`, persisted in
  `runtime\config\memory.json` and in effect within a second;
- `/api/vm/status`, as `adaptive_memory`.

A report whose stamp stops moving for 5 s is marked `stale`.

## Requirements and limits

- The WSM bus device (`[devices] bus = true`, or any bus device). It is added at a cold boot, with WsmBus.kext
  injected. Without it, wsm-memd runs in "watching only" mode (numbers, no balloon).
- **Commit charge.** In `discard`/`reset` mode the full `memory_mib` stays charged against Windows' commit limit
  (RAM + page file); only physical memory comes back. Task Manager's "In use" drops, "Committed" does not. `decommit`
  returns the commit charge too, if the probe shows WHPX accepts it.
- **Activity Monitor** in the Mac shows the balloon as "Wired Memory". `wsmg memory status` subtracts it.
- **The ceiling is the boot size.** To allow more than `memory_mib` later, boot with a larger `memory_mib`: the balloon
  starts at zero and comes down to used + headroom within a couple of minutes. The resource profiles
  ([resource-profiles.md](resource-profiles.md)) can then stay at one size.
- **Not hot-unplug.** macOS still sees `hw.memsize` = the boot size; what it cannot use is wired by the balloon.
- **Snapshots are already blocked** for this VM (WHPX and reims-graphics-pci), so a balloon in a snapshot is not a
  concern.

## Alternatives considered

| Option | Verdict |
|---|---|
| virtio-balloon (QEMU's own) + an Apple driver | No macOS driver for this kind of VM is known. `AppleVirtIO` on Intel macOS may have one; check on the dev VM with `ioreg -l \| grep -i balloon` and `kextfind -b com.apple.driver.AppleVirtIO`. It would still need the Windows discard patch, and the host would steer it with no say from the Mac (the opposite of the rule above). |
| ACPI memory hot-unplug | macOS does not support it. |
| Smaller fixed sizes / resource profiles | Exist ([resource-profiles.md](resource-profiles.md)); need a restart, and pick numbers instead of following use. |
| Windows working-set trim from outside (`EmptyWorkingSet` on QEMU) | Trims hot pages too (the guest faults them straight back) and pages the rest to the page file: slower, and nothing is really freed. |
| Policy in the kext | Harder to change and test; user space can be updated with the payload, and the kext stays small and safe. |

## First runs

The owner's Mac is never used. Dev VM and PC only.

1. **PC, before anything else:** `tools/whp-memprobe` (no QEMU, no Mac, nothing installed). Its `RESULT` line decides
   the `balloon=` mode, or whether this can only report.
2. **Dev VM, no new kext:** `wsmg build` and `wsmg memory dry-run`. This checks the statistics and what the policy would
   do on a real macOS: idle, then a big build, then closing it.
3. **Dev VM (disposable), new QEMU + kext:**
   - `ioreg -c WsmBusPCI` shows `WsmBusBalloonCaps`;
   - `wsmg memory enable`, then watch `wsmg memory status` and the QEMU process in Task Manager;
   - stress it: `stress-ng --vm` or a large build;
   - kill wsm-memd with `-9` and check that the kext gives everything back after 30 s;
   - reboot the guest and check that macOS sees all of its RAM.
4. Then the Manager page (not written yet: the numbers are in `/api/vm/status` → `adaptive_memory`).

## Idle CPU (separate from memory)

The user saw 59–70 at idle. Earlier measurements (roadmap #18, [per-window-capture.md](per-window-capture.md)) found
QEMU at ~270% (of one core) with a few windows open. The causes there were WindowServer and replayd work driven by
screenshot polling, plus guest daemons (Spotlight, `mds`, `installd`). The existing levers are:

- `wsm-trim.sh`;
- the persistent `--sckstream` capture;
- the CPU cap ([host-resources.md](host-resources.md));
- idle pause.

To tell which applies, the number needs its unit: Task Manager's CPU % of the whole PC, or `top`'s % of one core
inside macOS.
