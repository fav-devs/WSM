# Adaptive memory: macOS holds what it uses, Windows gets the rest

Status: **written and tested on Linux only** (branch `feature/adaptive-memory`). The policy, the daemon loop, the
Windows-side report and `wsmg memory` have tests. The kext and the daemon's macOS file pass a syntax check against the
macOS 15.5 SDK. The QEMU part has not been compiled against QEMU. There was no Mac and no Windows PC to run anything
on. **The first thing to run is [`tools/whp-memprobe`](../tools/whp-memprobe/README.md) on the PC** (see
[First runs](#first-runs)).

**Update (Windows release on section RAM):** the policy and `wsmg memory dry-run` worked on a real Mac, and the probe's
version 1 showed every release call working on VirtualAlloc'd memory. On the real VM the release failed and
`balloon=discard` hung the guest, because WSM's guest RAM is not VirtualAlloc'd memory but a **shared section**
(see [Section-backed RAM](#section-backed-ram-wsms-real-layout)). The device now defaults to `balloon=off`; the mode for
section RAM is **`trim`**, turned on from Windows with `wsm memory release trim` (written into vm.toml) plus
`wsmg memory enable` in the Mac, and checked with `wsm memory verify`. Probe version 2 tests the section layout. None of
this has run on a PC yet.

**Update (on by default, real Mac):** adaptive memory now works on the real Mac with `trim-reset` (numbers in
[Measured on the real Mac](#measured-on-the-real-mac-trim-reset)), and a new install sets it up by itself
([Setup on a new install](#setup)). `release` defaults to `auto`. Both sides protect themselves
([Self-protection](#self-protection)), and the Manager has a Memory section on its Resources page ([Manager](#manager-memory-page)).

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

And after real use (Xcode): the allowance is driven by what macOS **actually** uses now, not held high because of a
past spike. Within 10-20 s of the use dropping, macOS holds its use + about a headroom; when the use rises it gets more
at once.

```
used        = anonymous memory (active, inactive, speculative; not purgeable) + wired (without the balloon) + compressor
              (Activity Monitor's "Memory Used")
need        = used, with compressed pages counted at their full size          (what the target is built on)
reclaimable = free + file cache + purgeable                                    (macOS drops these when it needs a page)
allowance   = what macOS may use = RAM it booted with - balloon
target      = need + headroom (1 GB by default)
```

- **The file cache is not counted.** macOS fills any free RAM with it (Xcode's index, SDKs, DerivedData) and drops it
  the moment something else needs the page. Counting it would make "used" always equal "everything". Nothing that
  macOS can drop holds RAM.
- **Compressed pages count at their full size.** Taking pages makes macOS compress some idle app memory (and sometimes
  say "warn") even with file cache left. Counted at the compressed size, that lowered "used", so the next shrink took
  more, macOS compressed more... Counted at full size, a shrink cannot pull its own target down.
- **Grow at once, following the use.** As soon as need + headroom is above the allowance, the allowance goes to need +
  headroom (in 64 MB steps), within a second. A build that climbs from 2 to 7 GB gets 3, 3.2, 3.4, ... 8 GB on the way.
  It does not get 10 GB at the first sign of load.
- **One more headroom on real shortage only.** "Real" means one of:
  - memory pressure critical;
  - pages coming back from the compressor or swap (decompressions + swap-ins) faster than 10 MB/s (`refault_rate`), or
    file pages read back that fast while free + inactive memory is low;
  - memory pressure warn, or compressing / swapping out faster than 10 MB/s (`starve_rate`) while free + inactive is
    below half the headroom. Neither counts when it is our own doing (next point).

  A fast burst, for example a linker taking 1.5 GB in a second, gets an extra step at once.
- **Our own shrink: no grow, no long pause.** Within the hold (10 s) after a shrink, while the need has not grown by a
  quarter headroom since:
  - compressing and warn are put down to the shrink: no grow. A warn makes the next steps half as big and waits 5 s
    (`backoff_s`), not half a minute;
  - pages coming back near the bottom (less than two headrooms macOS could drop) mean the step went too far: that one
    step is given back at once ("macOS needed that back"), once per step, then 5 s and half-size steps. Pages coming
    back with plenty to drop are churn, and after a back-off they are macOS filling the room it got back: no grow.
  Critical pressure always counts.
- **Shrink in proportion, fast.** A step is half the slack above the target (`shrink_pct` 50), at least 128 MB
  (`shrink_step_mib`) and at most 1 GB (`shrink_step_max_mib`), once a second while big (`shrink_fast_interval_s`) and
  every 2 s near the target (`shrink_interval_s`). A step never goes past what macOS can drop (reclaimable less half a
  headroom: "nothing macOS can drop").
- **The only wait is short: `hold_s` (10 s).** The surplus must have lasted 10 s, the last grow must be 10 s old, and a
  shrink aims at the highest need of the last 10 s. Nothing older counts: not a shortage a minute ago, not a peak. A
  release starts once the slack above that is at least the hysteresis (256 MB), so noise does not pump the balloon; once
  it runs it goes all the way to the target.
- **The Xcode spike** (real Mac: "macOS 3983 MiB in use, may use 9216 of 10240 MiB" for minutes after Xcode, QEMU at
  9-10.9 GB): in the model, 4 → 9 GB and back to 4 GB, the release starts 10-11 s after the drop and macOS may use
  5.1 GB (use + headroom) 20 s after it, with or without pressure during the spike. The old policy held 9 GB for the
  90 s cooldown after a shortage, then crept down.
- **Opening a big app by mistake** raises the allowance by what that app really uses (say 700 MB), and that goes back
  within 30 s of closing it.
- **Limits.** Never below the floor (2 GB by default) and never above what macOS booted with. A limit set on the
  Windows side is honoured unless macOS needs more: it never gets less than need + a quarter of the headroom.
  "The PC is low on memory" (less than 1.5 GB or a tenth of its RAM available) removes the waits and shrinks 512 MB a
  second (still not under warn pressure).

All of this is [`wsm_mem_policy.c`](../src/wsm-guest-agent/memory/wsm_mem_policy.c): pure C, a decision per sample.
Its tests run it against a model of macOS's memory manager (apps, compressor, file cache, wired)
([`tests/memory`](../tests/memory)). They cover:

- idle settles at use + headroom;
- the floor;
- a build ramp that never compresses;
- a 1.5 GB burst;
- a fast shrink after a build;
- an app opened by mistake;
- 30 minutes of ±200 MB noise a second: the allowance never moves more than 192 MB;
- pressure and compression signals;
- the idle trace measured on the clone: macOS compresses 30% of every balloon step out of idle app pages. The policy
  settles at use + headroom with no grow. Then a 4200 MB hog takes the allowance from ~3 to 6.9 GB within 30 s, also
  when it starts in the middle of a shrink;
- the same trace with macOS touching a fifth of those pages again every second (refaults): a few one-step back-offs, no
  shortage, settled within the hysteresis of the target, then quiet for 30 minutes;
- the Xcode spike, 4 → 9 GB → 4 GB in 10 GB with a file cache bigger than RAM, slowly and all at once with pressure:
  within use + 1.5 GB 20 s after the spike ends and at use + headroom by 30 s;
- a build that ran out: no hold afterwards, within use + 1.5 GB 30 s after it ends;
- the rules one by one (our compressing, our warn and the 5 s pause, a refault back-off and what follows it,
  compressing with and without free + inactive, file page-ins, the reclaimable cap);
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

| `balloon=` | RELEASE | RECLAIM | Frees | RAM |
|---|---|---|---|---|
| `off` (default) | counted only | | nothing | any |
| `trim` | `VirtualUnlock` alone: the pages leave QEMU's working set | nothing (the next touch faults them back, contents kept) | physical RAM, after Windows compresses or writes them out | **section (WSM)** or private |
| `trim-reset` | `VirtualAlloc(MEM_RESET)` on the view, then as `trim`; a refused reset still trims | nothing | physical RAM, without a pagefile write | section, experimental |
| `discard` | `DiscardVirtualMemory`; falls back to `reset` | nothing | working set | private only |
| `reset` | `VirtualAlloc(MEM_RESET)` + `VirtualUnlock` | nothing | working set | private only |
| `decommit` | `VirtualFree(MEM_DECOMMIT)` | `VirtualAlloc(MEM_COMMIT)`, may fail | working set and commit charge | private only |

On shared RAM (`share=on`) the device turns `discard`, `reset` and `decommit` into `trim`, with a warning in QEMU's log.
`BAL_CAPS` says which mode runs, whether the RAM is shared (`SHARED_RAM`) and, in the trim modes, asks the kext to zero a
chunk before RELEASE (`ZERO`): zero pages cost Windows' compression store almost nothing, and no macOS data reaches the
pagefile.

- A bitmap of released pages makes the commands idempotent and gives `BAL_PAGES`. A VM reset gives everything back
  (in `decommit` mode it re-commits the whole RAM, and aborts if Windows cannot, rather than run a guest with holes).
- If something in the VM disables RAM discard (VFIO), the mode falls back to `off`.
- `BAL_NS` totals the time spent in these calls.

### Section-backed RAM (WSM's real layout)

**Why the RAM is a section.** WSM starts QEMU with `-machine q35,memory-backend=ram` and
`-object memory-backend-ram,id=ram,size=…,share=on` (reims-ctl's `qemu.rs`, `section_ram()` on Windows; WSM's own
`vm_manager.cpp` does the same). In reims-vgpu's QEMU a shared RAM block on Windows is `qemu_win32_ram_alloc`:
`CreateFileMapping(INVALID_HANDLE_VALUE, PAGE_READWRITE)` (a pagefile-backed `SEC_COMMIT` section, committed whole) and
one `MapViewOfFile` of it, whose handle the RAMBlock keeps (`qemu_ram_get_section`). `reims-graphics-pci` hands that
handle to reims-vgpu's library, **in QEMU's own process**, which maps views of guest buffers from it
(`VirtualAlloc2` placeholders + `MapViewOfFile3`, `reims-vgpu-vulkan/src/os/windows/vm.rs`) so the GPU reads guest pages
in place. Private memory cannot be mapped twice on Windows, so `share=off` would break the GPU.

**Can the ballooned ranges be private?** Not without changing QEMU's RAM and the library: any guest page can become a
GPU buffer after a deflate, and the library needs a section and an offset for it. A split (one section per 2 MiB chunk,
closed while ballooned) would also return the commit charge, but every buffer spanning chunks would need several
handles in the library, and QEMU would have to unmap and remap the GPA range in WHPX. Unmapping a view alone frees
nothing: the section keeps its pages until it is closed (the probe's `unmap` method measures this).

**Why `balloon=discard` hung the guest (analysis, to be confirmed by the probe).** `DiscardVirtualMemory`,
`OfferVirtualMemory`, `MEM_RESET` and `MEM_DECOMMIT` are documented for private memory. On a view of a shared section:
- `decommit` is refused (a view cannot be decommitted): the "release fails" seen;
- `discard` was the only call that did not simply fail. Discarding a page of a section that WHPX maps into the
  partition and the library may map again leaves either a hypervisor mapping or a second view on a page the section no
  longer uses, or a page that faults as inaccessible (as offered memory does). Either way the guest or the GPU reads
  something other than what was written: the guest's GPU command buffers in reclaimed pages are not what the library
  sees, and WindowServer waits on a GPU that never completes, which looks like a hang. A vCPU blocked on a host fault
  that never resolves would hang too.

The probe's section run checks exactly these: each call on QEMU's view, then the guest re-reads under a watchdog, and
the guest, QEMU's view and the library's view must see each other's writes. Whatever the cause, the fix is the same: on
shared RAM QEMU no longer calls any of them.

**What works on a section: trimming the working set.** `VirtualUnlock` on memory that is not locked takes the pages out
of the process's working set (documented; it then fails with `ERROR_NOT_LOCKED`, which the device treats as success).
For a section page that is all it does: the page goes to Windows' modified list with its contents, is compressed or
written to the pagefile, and its RAM is reused. Nothing in WHPX or the second view points anywhere new; the next touch
faults the same contents back, as after `EmptyWorkingSet`. reims-vgpu measured that last case on this exact layout
(its docs/qemu.md, "first touch and the working set"): pages taken out with `EmptyWorkingSet` on QEMU came back on the
guest's touch at 19 to 32 us a page, 1.0 to 1.7 host faults a page, with the guest running correctly. `trim` is that,
limited to the balloon's pages, which macOS does not touch until a deflate.
- Physical RAM comes back; **the commit charge does not** (the section stays committed).
- A page the library still has mapped and touched stays resident (the probe's `trim-held`): the trim frees less, it
  does not break anything.
- After a deflate, macOS's first touch of each page is a soft fault from the compression store or a read from the
  pagefile, not a zero page. The kext zeroes each chunk before RELEASE so that these pages compress to nothing.
- `trim-reset` adds `MEM_RESET` first, so Windows may drop the pages without writing them. Whether Windows accepts
  `MEM_RESET` on a view, and whether the guest stays coherent after it, is what the probe's `trim-reset` row decides;
  until it passes on a PC, use `trim`.

**virtio-balloon free page reporting / hinting.** QEMU's `virtio-balloon` with `free-page-reporting=on` lets a guest
report free pages without inflating, so a guest never waits on a balloon. It needs a virtio-balloon driver in the
guest (macOS has none for this VM; see [Alternatives considered](#alternatives-considered)), and on Windows QEMU's
discard path (`ram_block_discard_range`) is `-ENOSYS`, so the host side would need the same trim patch. WsmBus.kext
does the same with the device it has instead: see [Free-page hints](#free-page-hints).

<a id="free-page-hints"></a>
### Why QEMU stayed at 9-10 GB after Xcode, and free-page hints

On the real Mac after Xcode: macOS used 4 GB, may use 9216 of 10240 MiB, the balloon held 1024 MiB and Windows had
freed all 1024 MiB of it, and QEMU's working set stayed at 9-10.9 GB for minutes. The released count was right: every
page the balloon held was gone from Windows. The working set followed the **allowance**, not the use:

- every page inside the allowance had been touched once (Xcode's apps, then its file cache filling what they freed),
  and a touched page stays in QEMU's working set until something trims it. Windows does not know which guest pages
  macOS considers free or cache;
- the allowance was stuck at 9216 MiB because the old policy held it at the highest use of the last 90 s after a
  shortage and then crept down. So the balloon held only 1 GiB and only 1 GiB left the working set.

The policy fix brings the allowance down to use + headroom within 20 s. On top of that, wsm-memd now hands macOS's
**free** pages to Windows without keeping them. On a quiet tick (no balloon move, normal pressure), when macOS's free
memory grew by 256 MB or more since the last pass and at most every 10 s (`hint_s`; 0 = off), the kext takes that free
memory less a reserve (half a headroom, at least 512 MB; at most `hint_max_mib`, 2 GB, per pass), RELEASEs it to QEMU,
RECLAIMs it and frees it again at once (`WSMBUS_UC_FREE_HINT`). macOS keeps the pages; Windows drops them from QEMU's
working set until they are touched again. That is what an app that quits leaves behind. Notes:

- the kext takes all chunks of a pass before giving any back, so each 2 MiB is a different piece of free memory;
- it does not zero them (unlike the balloon): they hold nothing, and a write would only bring them back. In plain `trim`
  mode their old contents may go to the pagefile; `trim-reset` (the default on WSM's RAM) drops them;
- not in `decommit` mode (a page given back must be re-committed there, which can fail);
- an older kext (no such selector) turns hints off with one log line; `wsmg memory status` shows how much went.

The file cache is not free memory: only the balloon (a lower allowance) makes macOS drop it.

### wsm-memd: the policy in the Mac ([`wsm_memd_mac.c`](../src/wsm-guest-agent/memory/wsm_memd_mac.c))

Part of the guest payload, built by `build-all.sh`, installed and driven by `wsmg`. Once a second it:

1. reads `host_statistics64(HOST_VM_INFO64)` (free, inactive, app, purgeable, file cache, wired, compressor and what
   it holds uncompressed; compressions, decompressions, swap-outs, swap-ins, page-ins), `hw.memsize` and
   `kern.memorystatus_vm_pressure_level`;
2. adds the PC's side from the bus header (limit, "PC is low", "off");
3. asks the policy;
4. moves the balloon (grow: all at once; shrink: in proportion, at most 1 GB a second);
5. on a quiet tick, a free-page hint (above);
6. writes the report for Windows and a status file.

**Reporting never waits on anything slow.** On the real Mac the report went stale (`(report is stale)` in
`wsm memory status`) while Windows' CPU was busy. Now:

- wsm-memd runs at nice -10 (the plist's `Nice`, and `setpriority` itself), `ProcessType` Interactive, the loop at
  user-initiated QoS;
- a heartbeat thread (user-interactive QoS) re-publishes a fresh reading with the last decision whenever the loop has
  not published for 1.5 s, for example while a balloon step waits for macOS to free memory;
- `memory.json` is written by its own thread, so a slow disk never holds up the loop;
- ticks keep a 1 s cadence on the clock;
- a stall (two ticks 30 s or more apart) with normal pressure after it is Windows being busy, not the balloon: wsm-memd
  logs it, restarts its rates and steers on. Only a stall with warn or critical pressure after it trips the safety.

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

Shows what macOS uses, what it may use, what went back and the last decision. The first line names how Windows frees
the pages and how much it freed, for example `adaptive memory: on (balloon: trim-reset, Windows freed 2.7 GB)`. The
mode is the device's (`BAL_CAPS`); if the kext has not passed it on, it is what Windows says it started QEMU with
(marked "as Windows reports it"). A mode this build does not know is shown by number, never as `off`. An older
wsm-memd showed trim-reset as `off`; a status that says `off` while Windows freed pages now reads `releasing`. Add
`--json` for the raw status (`balloon_mode`, `balloon_mode_from`, `windows_mode`, `released_mib`, `qemu_ws_mib`,
`self_holds`, ...).

```bash
wsmg memory set headroom_mib 1536
```

Also `floor_mib`, `ceiling_mib`, `granule_mib`, `hysteresis_mib`, the release pace (`shrink_step_mib` 128,
`shrink_step_max_mib` 1024, `shrink_pct` 50, `shrink_fast_interval_s` 1, `shrink_interval_s` 2), the two short waits
(`hold_s` 10, at most 60; `backoff_s` 5), `starve_rate` and `refault_rate` (pages per second, 2560 each), free-page
hints (`hint_s` 10 with 0 = off, `hint_max_mib` 2048), and `enabled`. Settings live in
`/Library/Application Support/WSM/memory.conf` and are reloaded with SIGHUP. The long waits of the first policy
(`shrink_after_s`, `clean_wait_s`, `cooldown_s`, `warn_pause_s`) are ignored; `wsmg memory enable` takes them out of
an older `memory.conf` (one that `memory enable` wrote had `shrink_after_s = 60`).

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
- **host block:** written by wsmd once a second. It holds the PC's total and available memory, QEMU's working set,
  the user's limit, the `balloon=` mode this QEMU was started with (`bal_mode`, mode + 1, 0 = not told), and the flags
  "PC is low" and "adaptive memory off".

wsmd's DeviceHost does this in the bus thread. The live state is served by:

- `GET /api/settings/memory`: `{"ok":true,"adaptive":true,"limit_mib":0,"release":"auto","qmp":{...},"state":{...}}`,
  plus `"off_reason"` when WSM turned release off by itself;
- `POST /api/settings/memory`: `{"adaptive":false}` / `{"limit_mib":6144}` / `{"release":"auto"}`, persisted in
  `runtime\config\memory.json`; `adaptive` and `limit_mib` are in effect within a second, `release` at the next start of
  macOS (the answer says so in `note`);
- `/api/vm/status`, as `adaptive_memory`.

A report whose stamp stops moving for 5 s is marked `stale`.

**When the Mac stops reporting** (`StaleTrim`, `state.stale_trim`): the balloon cannot move then, and QEMU's working
set would stay where it was, often at a peak. After 15 s without a fresh report, and only if adaptive memory was
steering, wsmd trims QEMU's working set toward the last known use: never below what macOS last used + its headroom +
QEMU's own overhead (the working set above the allowance in the last fresh report, at least 512 MiB), only when it is
more than 256 MiB above that, one step of at most 1 GiB every 5 s. Each trim is one-shot: wsmd sets a hard maximum
working set on QEMU (`SetProcessWorkingSetSizeEx`) and puts the old limits back at once. Pages only leave the working
set for Windows' standby list; nothing is lost, and macOS gets each page back on its next touch. A fresh report ends
it; if Windows refuses (no quota right on QEMU's process) it stops trying until then. `wsm memory status` says when it
is trimming and how far the last trim went. The Mac's report also carries the free-page hints so far (`hinted_mib`).

**The host half is on by default: `release = auto`.** `release` (`auto`, `off`, `trim`, `trim-reset`; the private-RAM
modes are not offered by name) is the vm.toml flag: wsmd writes it as `balloon=` on the `wsm-bus-pci` device in vm.toml's
extra arguments, always explicitly, since device builds before this change defaulted to `discard`. `auto` becomes
`trim-reset` when guest RAM is a shared section (WSM's layout; `share=on`), and `discard` on private RAM (vm.toml says
`share=off`). A `release` other than `off` adds the bus device by itself. Windows gets RAM back only when both halves
are on, and a new install turns both on ([Setup](#setup)). `/api/settings/memory`'s `state.release` is the resolved
mode; `started_release` is what this macOS was started with.

**The host-side check** (`ReleaseCheck`, `state.verify`): once a second wsmd reads QEMU's working set and private bytes
(`qemu.pid`), the PC's available RAM and commit charge, and compares them with a baseline taken when the amount macOS
gave back last fell (a deflate, a VM restart). Verdicts: `idle` (under 128 MiB given back), `measuring` (it moved in the
last 5 s), `returned` (QEMU's working set fell by at least half of what was given back), `partly` (10 to 50%), `kept`
(less: release off, or the library holds the pages). The working set moves with everything the guest does, so this is
evidence, not an account; the PC's available RAM and commit are shown beside it (commit stays put with `trim`).

QEMU's process is the default VM's (`vms\wsm-default\qemu.pid`). When that VM is not running, it is the one other VM
under `vms\` whose QEMU runs: a clone started for a test, so `wsm memory verify` works there too. With two or more
running there is no telling which one reports, and the check waits. The check starts over whenever the process
changes. `wsm memory status` also says when the `release` setting differs from the one this macOS was started with.

`wsm memory` on Windows: `status` (settings, the resolved mode, why WSM turned it off, whether QMP answers, the Mac's
numbers, QEMU's working set, the verdict), `release auto|off|trim|trim-reset`, `on`, `off`, `limit <MiB>|0`, `verify [--json]` (exit 0 returned, 1 partly or kept, 3 nothing to
judge yet).

<a id="setup"></a>
## Setup on a new install

Adaptive memory is on by default. Nothing needs to be done by hand on a new install:

1. **Windows, first start.** wsmd writes `-device wsm-bus-pci,...,balloon=<auto resolved>` into vm.toml through the
   device settings code (`DeviceHost::qemu_args`, rewritten by `RuntimeHost::apply_profile` when vm.toml differs). The
   provisioner and that rewrite also add WSM's own QMP socket (`-qmp unix:<vm dir>/wsm-ctl.sock`), so wsmd always
   reaches QEMU ([the QMP bug](#measured-on-the-real-mac-trim-reset)).
2. **First boot** (unattended setup, [unattended-setup.md](unattended-setup.md)). It records the wish in
   `/Library/Application Support/WSM/memory-setup.conf`: `adaptive = yes|no` and an optional `limit_mib`. These come
   from `memory_adaptive` and `memory_limit_mib` in `wsm-provision.conf` (`build-provision-image.py --memory on|off
   --memory-limit-mib N`, or `provision-guest.ps1 -Memory on|off -MemoryLimitMib N`).
3. **The guest payload install** (`wsmg install`, run by wsmd when macOS connects) calls `memory_auto`. If the user
   turned it off (`wsmg memory disable`, or the wish says no), it stops. If WsmBus.kext is not loaded and this is a
   provisioned install, it puts the shipped kext into OpenCore once (`wsmg memory kext install`); it is set up after
   the next restart. Otherwise it runs `wsmg memory setup`.
4. **`wsmg memory setup`** checks every piece and enables only when all are OK. It is idempotent and never leaves a
   half-enabled state: a failed enable is taken back.

```
OK   kext      WsmBus.kext loaded
OK   device    wsm-bus-pci present
OK   balloon   balloon=trim-reset (WsmBusBalloonCaps 21474836483)
OK   daemon    wsm-memd built
OK   root      passwordless sudo
OK   dry-run   reads macOS: uses 2.0 GB of 8.0 GB, would allow 3.0 GB
OK   enable    wsm-memd runs as com.wsm.memd
```

Each FAIL line has a `fix:` line. `wsmg memory doctor` runs the same checks without changing anything, plus whether
wsm-memd runs and what Windows started the device with. `wsmg doctor` folds them in as warnings: adaptive memory is
optional, so it is never a failure there.

**Opting out:** `memory_adaptive=no` in `wsm-provision.conf`; `[memory] adaptive = false` in
[wsm.toml](wsmfile.md#memory); Resources > Memory in the Manager; `wsm memory off` on Windows; or `wsmg memory disable` in the
Mac (an install does not turn it on again).

<a id="the-kext"></a>
**The kext.** WsmBus.kext must be in OpenCore's `EFI/OC/Kexts` with a `Kernel > Add` entry.

- The OpenCore image is built by reims-ctl (`update-opencore`), which does not take extra kexts from WSM. So WSM adds
  the kext from inside the Mac, with `inject-kext.sh`. The script ships in the guest payload
  (`packaging/qemu/virtio-fs-wsm/inject-kext.sh`).
- The kext itself ships as a prebuilt `bin/WsmBus.kext`, built on a Mac with
  `src/wsm-guest-agent/bus/kext/build.sh` and passed to `build-guest-bundle.py --prebuilt`.
- `wsmg memory kext status` shows whether it is loaded, shipped and injected; `wsmg memory kext install` injects it
  (restart macOS afterwards).
- On the real Mac the same is done by hand: copy `WsmBus.kext` and `inject-kext.sh` over (`C:\wsmq\xfer\inject-kext.sh`
  on the PC), run `sudo bash inject-kext.sh /tmp/WsmBus.kext`, then reboot. `packaging/qemu/real-mac-amd/deploy.ps1
  -WithBus` automates that.

<a id="self-protection"></a>
## Self-protection

**In the Mac (wsm-memd).** While the balloon holds memory, wsm-memd gives everything back and stops steering when:

- memory pressure stays critical for `safe_critical_s` (20 s); or
- macOS stalls under pressure: its own loop misses `safe_stall_s` (30 s) and the pressure is warn or critical right
  after, for example a hang for want of memory. A stall with normal pressure after it is Windows being busy (a host CPU
  stall, a paused VM): it is logged and steering goes on (`stalls` in the status).

It logs why ("safety: memory pressure critical for 20 s while the balloon held 3072 MiB ..."). Then it tries again
after `safe_retry_s` (30 min). After the third trip it stays off until wsm-memd restarts (`wsmg memory setup` restarts
it). The kext passes only the ACTIVE flag, so the reason text starts with `safety:`. `wsmg memory status`, `wsm memory
status` and the Manager show it. All three times are `wsmg memory set` keys (0 turns a check off).

**On Windows (wsmd's release guard, `meminfo.hpp release_guard`).** Every 5 s wsmd reads what QEMU wrote to its log
since the last look, and whether this QEMU's bus ever opened. It turns `release` off by itself when:

- QEMU says `wsm-bus-pci: cannot give the guest its RAM back` (out of commit); or
- QEMU refused `balloon=` (an older QEMU); or
- QEMU ran with the device for 5 minutes and the bus never opened.

memory.json keeps `off_reason`. While it is set, the host block says OFF, so wsm-memd gives macOS everything back
immediately; the new release mode applies at the next start. `wsm memory status` and the Manager say why. Choosing
`release` or `adaptive` again (`wsm memory release auto`, the Manager, wsm.toml) clears it.

<a id="manager-memory-page"></a>
## Manager: Memory section

Resources > Memory in the WinUI Manager (`Sections/MemorySection`, model in `Memory.cs`; `--page Memory`):

- **Memory settings:** adaptive memory on/off; a ceiling slider from 2 GB to macOS's RAM, whose right end means no limit; and
  how Windows takes memory back (Auto, Trim, Off). A change of the last one shows the "Restart macOS to apply" notice
  with a Restart button.
- **Check now:** the release check (`state.verify`) in words.
- **Live:** what macOS uses, what it may use, what it gave back, and QEMU's working set, with a 10-minute chart.
- **Status line:** working, waiting for restart, waiting for macOS, or off because ... (the user, WSM's own reason,
  the bus, safety).
- **Advanced:** room to spare and giving-back speed. These are set in macOS through `wsmg settings memory-headroom` /
  `memory-shrink` (`headroom_mib` 512/1024/2048, `shrink_step_max_mib` 256/1024/2048).

## Requirements and limits

- The WSM bus device (`[devices] bus = true`, or any bus device). It is added at a cold boot, with WsmBus.kext
  injected. Without it, wsm-memd runs in "watching only" mode (numbers, no balloon).
- **Commit charge.** In the trim modes (and `discard`/`reset` on private RAM) the full `memory_mib` stays charged
  against Windows' commit limit (RAM + page file); only physical memory comes back. Task Manager's "In use" drops,
  "Committed" does not. Returning the commit charge on section RAM needs the split described in
  [Section-backed RAM](#section-backed-ram-wsms-real-layout).
- **Pagefile.** Trimmed balloon pages are zero (the kext zeroes them), so Windows' memory compression keeps them for
  almost nothing; where it writes them out instead, a deflate reads them back on first touch.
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
| Windows working-set trim from outside (`EmptyWorkingSet` on QEMU) | Trims hot pages too (the guest faults them straight back). The `trim` mode is the same call limited to the balloon's pages, which macOS does not touch, so nothing comes straight back. |
| `share=off` (private RAM, where `discard`/`decommit` work) | Breaks reims-vgpu: its library maps guest buffers from the section. |
| One section per chunk, closed while ballooned (returns commit too) | Needs QEMU's RAM as many sections and the library to take several handles; later, if commit matters. |
| Policy in the kext | Harder to change and test; user space can be updated with the payload, and the kext stays small and safe. |

## First runs

The owner's Mac is never used. Dev VM and PC only.

1. **PC, before anything else:** `tools/whp-memprobe` version 2 (no QEMU, no Mac, nothing installed;
   `tools\whp-memprobe\build-and-run.ps1 -MiB 2048`). Its section run decides the `balloon=` mode (`trim`,
   `trim-reset` or `off`) and shows whether `discard` on a section hangs or breaks coherence.
2. **Dev VM, no new kext:** `wsmg build` and `wsmg memory dry-run`. This checks the statistics and what the policy would
   do on a real macOS: idle, then a big build, then closing it.
3. **Dev VM (disposable, e.g. the clone `wsm-clone-amdtest`; never the owner's Mac), new QEMU + kext:**
   - `wsm memory release trim` on Windows, then start the clone; QEMU's log must not show a balloon warning, and
     `ioreg -c WsmBusPCI` shows `WsmBusBalloonCaps` with mode 4 (`trim`) and `SHARED_RAM` (bit 2);
   - `wsmg memory enable`, then watch `wsmg memory status`, `wsm memory status` and `wsm memory verify` (expect
     `returned`, commit unchanged);
   - use the GPU while ballooned (a 3D page, window resizes, video) and after a deflate: nothing may hang;
   - stress it: `stress-ng --vm` or a large build;
   - kill wsm-memd with `-9` and check that the kext gives everything back after 30 s;
   - reboot the guest and check that macOS sees all of its RAM.
4. Then Resources > Memory in the Manager ([Manager](#manager-memory-page)).

## Measured on the real Mac (trim-reset)

Deployed on the owner's Mac by the PC side, with `release = trim-reset` and wsm-memd on: **works**.

| What | Result |
|---|---|
| QEMU's working set on Windows, idle | 9.3 GB → 4.0 GB in about 5 min (128 MB every 3 s) |
| Safari growing | allowance 4.5 → 6.5 GB in 10 s |
| Panics, hangs | none |

Next came the proportional release above. In the model, the same idle start reaches the target in about 40 s, or
about 110 s when macOS compresses 30% of every step and warns twice. A hog that grew the allowance by use goes back
about 35 s after it ends.

**`bus_open:false` on Windows.** `wsm memory status`, `wsm memory verify` and `/api/vm/status` said `bus_open:false`
although the guest worked. wsmd's side of the bus could stay closed for good:
- it gave up after one failed attach, and never started the thread again;
- it ran only when wsmd's settings asked for the bus, not when vm.toml had the device;
- it always opened `wsm-default`, whatever `name=` vm.toml gave;
- `Local\` names are per Windows logon session, so a QEMU started from another session (an SSH login, a scheduled
  task) is out of its sight.

Now ([`bus_connect.hpp`](../src/wsm-runtime/include/wsm/bus/bus_connect.hpp)):
- the name comes from the running VM's vm.toml;
- it retries for ever and reconnects when QEMU's process changes;
- it starts when vm.toml has the device;
- when QEMU runs in another session, it also tries that session's namespace (`Session\<n>\`; whether Windows allows
  that across sessions is not verified).

`memory_json()` has a `bus` object: the name, the object tried, the Win32 error, both session ids and the reason.
`wsm memory status` prints the reason (`why: ...`).

**The real cause: QMP.** A deploy of that build to the real Mac found what actually kept the bus closed. wsmd never left
state `starting`, so it never watched the bus. `RuntimeHost::qmp_socket()` pointed at `vms\wsm-default\qmp.sock`.
The installed reims-ctl creates its QMP socket only under `%TEMP%\reims-ctl\<hash>.qmp`. So every QMP check failed,
and the state never became "running".

The workaround, applied by hand, was a `-qmp unix:…/vms/wsm-default/qmp.sock,server=on,wait=off` line in vm.toml. With
it the state became `ready`, the bus opened, and `wsm memory verify` said `returned`: 6.9 GB given back, working set
−64%. The fix ([`qmp_locate.hpp`](../src/wsm-runtime/include/wsm/qmp_locate.hpp)) has three parts:
- **WSM's own socket.** The first start, and the provisioner, add
  `-qmp unix:<vm dir>/wsm-ctl.sock,server=on,wait=off` to vm.toml's extra args. This works through the device
  settings code that already writes `balloon=`, so a start that lacks it rewrites vm.toml once.
- **Finding the socket.** wsmd tries these in order and uses the first that exists:
  1. its own socket, if vm.toml has it;
  2. any other `-qmp` in vm.toml;
  3. `vm dir\qmp.sock`;
  4. the newest `%TEMP%\reims-ctl\*.qmp`.
- **The bus no longer waits for QMP.** The watcher starts when QEMU's process runs.
  - If QMP still does not answer 2 minutes after QEMU started, the state is `ready` without it.
  - `/api/vm/status` has `qmp_socket` and `qmp_from`.
  - `wsm memory status` says when QMP does not answer and where wsmd looked.

### With the proportional release (real Mac, trim-reset)

| What | Before | Proportional release |
|---|---|---|
| QEMU's working set, idle | 9.3 GB → 4.0 GB in ~5 min | 8.5 GB → 5.8 GB in 20 s, 4.6 GB in 50 s, 4.0 GB at ~2 min |
| Safari growing | allowance 4.5 → 6.5 GB in 10 s | allowance 3.3 → 4.4 GB in 7 s |
| `wsm memory verify` | — | `returned`: 6.9 GB given back, working set −64% |

## Measured on the clone (trim-reset)

The first live run, on the disposable clone `wsm-clone-amdtest` (never the owner's Mac), with `release = trim-reset`
and wsm-memd on: **passed**.

| What | Result |
|---|---|
| QEMU's working set on Windows, idle | 5.7 GB → 3.0 GB |
| A 4200 MB memory hog in the guest | allowance 3 → 5 GB in about 30 s |
| Hangs, panics, GPU trouble | none |

Two bugs showed up, both fixed since:

- **Flapping at idle.** In the first minutes wsm-memd's log had about 34 grows against 61 shrinks. Every grow said
  "compressing/swapping". The old pacing took 256 MB a second, so macOS compressed idle app pages to make room, at well
  over the 10 MB/s that counted as a shortage. The policy then grew by a whole headroom and shrank again a minute
  later. The first fix was a 90 s cooldown and slower pacing; after the Xcode spike on the real Mac (the allowance held
  at 9 GB for minutes while macOS used 4 GB) it is now compressed pages counted at full size, a 10 s hold and short
  back-offs ([The rule](#the-rule-the-owners)). The model in `tests/memory` reproduces the trace: no grows, settled at
  use + headroom.
- **`wsmg memory status` said `balloon: off` in trim-reset.** The clone's wsm-memd predated the trim modes and
  named every mode it did not know `off`. Unknown modes are now shown by number. Windows also passes the mode it
  started QEMU with as a second source, and wsmg says `releasing` when pages were freed under a mode named `off`.

To update a running guest after pulling: rebuild the guest bundle (wsmg and wsm-memd) and run `wsmg memory enable`
again, which restarts the daemon when the binary changed. The kext is unchanged by these fixes. A QEMU rebuild is not
needed either: the `bal_mode` value Windows writes only uses a spare field of the host block.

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

## Planned: freeze and wake

Status: **not built**. Idea taken from the simbox project's `vm standby` / `vm wake` (README claims about 47 ms to
pause and about 316 ms to wake, at 0% CPU; not verified by us).

When no Mac window is open for a while (and no Mac-to-Windows transfer, build or `ssh` session is running), pause the
VM through QMP `stop`, and resume it with `cont` when a window is opened, a file is dropped on the Mac or `wsm launch`
runs. While paused the VM uses no CPU, and the host can trim its working set (the same trim-reset path as the
balloon), so its RAM returns to Windows.

To settle before building it:

- **WHPX:** confirm `stop`/`cont` keeps the guest's clock and the virtio devices in step, and that the guest does not
  log a timer jump or drop the network connection.
- **Guest state:** the vgpu, the wsmd bus and `wsm_winshot` must reconnect cleanly after a resume (the SCK streams may
  need restarting).
- **Triggers:** wsmd decides, from open windows, active guest sessions (`ssh`, builds, simulators) and the idle timer.
  A build or simulator run must never be frozen.
- **UI:** a Manager setting (off by default), a "paused" state next to "ready", and a wake-up cost shown in the chip.
- **Test:** wake time, RAM returned while paused, and a long `xcodebuild` or simulator run that must survive.
