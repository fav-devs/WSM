# WSM bus: a multi-channel shared-memory transport between Windows and the Mac

Status: **implemented, tested on Linux only.** The QEMU device and the kext have not been compiled against QEMU or the macOS SDK. No Mac and no Windows machine
were available. `build.sh` / `add-to-tree.sh` do that on the owner's machines, and the first-run plan is in
[virtual-devices.md](virtual-devices.md#first-run-test-plan-disposable-dev-vm-only).

The bus carries the virtual devices described in [virtual-devices.md](virtual-devices.md): audio, camera, HID and a status feed.
Windows keeps the real hardware. The Mac gets virtual devices, fed over this channel.

## Why, and what it builds on

The native-storage work ([native-storage.md](native-storage.md)) proved the building blocks on the owner's PC:

- A custom QEMU PCI device whose BAR is host RAM that both sides touch without VM exits. Measured: BAR copy about 5 GB/s, a polling round trip of 0.2 µs, an MMIO exit of
  15 µs, doorbell + MSI 34 µs.
- A Mac kext injected by OpenCore that loads with SIP on and needs no approval prompt.

wsm-fs-pci uses these for 32 FUSE request/response slots. The bus uses the same mechanics for **channels**: long-lived, bidirectional,
streaming. Audio needs a steady 384 KB/s with a few ms of latency. A camera needs 3–40 MB/s. HID needs well under 1 ms per event.

## Decision: a sibling device, `wsm-bus-pci`, with its memory served outside QEMU

| Option | Verdict |
|---|---|
| Add channels to `wsm-fs-pci` | **No.** It would change a device that ships, has been measured and works. Its 128 MiB BAR is laid out as FS slots. Any bus bug could take the file system down with it. |
| Sibling device `wsm-bus-pci` with its own ring code inside QEMU (like `wsmfuse.dll` for FS) | Workable, but every device bridge would run inside QEMU's process, and changing a bridge means rebuilding or reloading QEMU. |
| **Sibling device `wsm-bus-pci` whose BAR1 is a named Windows section, served by wsmd** | **Chosen.** |

How the chosen option works:

- QEMU only creates `Local\WSM.Bus.<name>.shm` (BAR1) and two auto-reset events: `.doorbell` (the guest wrote DOORBELL) and `.irq` (raise the
  guest interrupt).
- wsmd's device host maps the same section ([`WinBusTransport`](../src/wsm-runtime/include/wsm/bus/win_transport.hpp)) and runs every ring.

What this gives:

- wsmd can restart or crash without touching the VM. The guest sees a new `host_epoch` and starts over.
- The bridges (WASAPI, Media Foundation, Raw Input) are written, updated and debugged as normal wsmd code.
- A bridge bug cannot corrupt QEMU's heap.

The "shared ring code" with wsm-fs is the *design*: the same register conventions (ID/CTRL/DOORBELL/IRQ_STATUS), the same MSI-or-INTx code, and the same want-interrupt
handshake (wsm-fs `IRQ_IF_WANTED`). The payload format is different (byte-stream frame rings, not request slots).

Cost: one more PCI slot, added at **cold boot only**. PCI hot-add does not work on the running VM (see native-storage.md). The device is therefore behind a setting
(`[devices] bus = true`, [wsmfile.md](wsmfile.md#devices)) and takes effect at the next macOS start.

PCI IDs: vendor 0x1234. Device 0x5748 is the bus, 0x5747 is wsm-fs, and 0x5746 is the probe.

## Layout ([`wsm_bus_proto.h`](../src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h): the contract, shared byte for byte)

```
BAR0 (4 KiB MMIO): ID 'WBUS'|ver, CTRL (ENABLE, IRQ_ENABLE), DOORBELL, IRQ_STATUS, SHM_SIZE, HOST_LINK, counters
                   version 2: BAL_CAPS, BAL_LIST, BAL_CMD, BAL_STATUS, BAL_PAGES, BAL_NS (the memory balloon)
BAR1 (default 64 MiB):
  [0, 4 KiB)        header: magic, layout version, host/guest epoch + state, pending bitmaps, want-wake flags;
                    at 2048 the memory report (guest block 128 B, host block 64 B, seqlocked)
  [4 KiB, 12 KiB)   channel table: 64 x 128 bytes (state, generation, class, device id, region, ring sizes, name)
  [16 KiB, end)     channel regions, page aligned: [host->guest ring][guest->host ring]
```

- **Rings.** Each ring is single-producer/single-consumer. `head` and `tail` are free-running 64-bit byte counters on separate cache lines. Frames are aligned to 8 bytes and never straddle the
  end; a PAD frame, or an implicit skip of under 24 bytes, fills the gap. Each frame has a 24-byte header: `len`, `type`, `flags` (FIRST/LAST fragment, KEY),
  `seq` (gaps mean drops), `aux` and `ts_ns`.
- **Credits / backpressure.** `credit` is an absolute byte position that only the consumer writes. The producer may publish only while
  `head_after <= credit`. A low-latency consumer, such as audio, keeps `credit = tail + window`, so at most `window` bytes are ever queued, whatever the ring size. When there is no room:
  - lossy streams drop the frame. The drop is counted in `dropped` and shows as a `seq` gap.
  - reliable ones set `prod_wait` and sleep until the consumer frees space.
- **Wake-ups without lost signals.** The sleeping side stores its want flag (`cons_wait`/`prod_wait` per ring, `guest_want_irq`/`host_want_doorbell` globally), issues
  a full barrier, re-checks, and only then sleeps. The waking side publishes, issues a full barrier, and signals only if the flag was set (it exchanges the flag to 0).
  - While the host is busy it does not ask for doorbells, so the guest writes cost no VM exit.
  - Likewise, the host interrupts the guest only when the guest said it is going to sleep.
- **Pending bitmaps.** `h2g_pending` and `g2h_pending` have one bit per channel. The receiver takes them with an atomic exchange, so a wake-up never scans 64 rings.
- **Validation.** Each side treats the other as untrusted. Every length, offset and counter read from shared memory is checked. A corrupt ring returns `E_IO`, and that
  channel is closed. The guest also checks each table entry against the BAR size before mapping it; this is tested in `test_c_guest_rejects_bad_table`.

## Protocol (control channel 0)

| Message | Direction | Meaning |
|---|---|---|
| HELLO / HELLO_ACK | guest → host / host → guest | version (major must match, minor additive), role, features (AND of both), epoch, agent string |
| DEV_ANNOUNCE | h → g | channel, generation, class, device id, flags, name, class descriptor (≤ 4 KiB, [`wsm_bus_devices.h`](../src/wsm-runtime/include/wsm/bus/wsm_bus_devices.h)) |
| DEV_REMOVE | h → g | the device is gone (sent after the region is released) |
| OPEN / OPEN_ACK | g → h / h → g | class parameters (for example the audio rate) / status: 0, `E_PERM` (disabled in the Manager, consent denied), `E_STALE`, `E_BUSY` |
| CLOSE / CLOSE_ACK | either | reason: normal, client died, device gone, protocol error |
| PING / PONG | either | t1, t2, t3 for clock sync |

Rules that matter:

- The **guest initiates** with HELLO when it sees a formatted header (`magic`, `host_state = READY`, a new `host_epoch`). The host answers and then announces every device.
- **Generations.** Each announce bumps `gen`. OPEN/CLOSE naming an old generation is refused (`E_STALE`), so a device replugged on Windows is never mixed up
  with its predecessor.
- **Removal while open.** The host sends CLOSE and waits for CLOSE_ACK, then releases the region and sends DEV_REMOVE. The kext **revokes the user mapping before
  it acknowledges**, so no Mac process can still be writing into memory that the host reuses. See the next point for how long it waits.
- <a id="closing-a-channel-a-process-has-mapped"></a>**Closing a channel a process has mapped.** Unmapping at once would make a real-time thread fault
  (coreaudiod's IO thread is in the middle of a copy, and coreaudiod would crash). So for a host CLOSE of a channel a process holds:
  1. The core reports `WSMBUS_EV_CLOSED` with `in_host_close` set, and the kext answers by setting `defer_ack`.
  2. The core holds the CLOSE_ACK (`ack_pending`) and the kext wakes the process.
  3. The process stops its threads' use of the rings and calls CLOSE. Only then does the kext unmap and send the ACK (`wsmbus_guest_ack_close`).
     After 1-2 s it does both anyway.
  4. Until the ACK, the host keeps the region (state Closing) and the channel cannot be reopened.

  When the session itself is lost (host restart, new epoch), there is no ACK to hold back and the mapping is revoked at once. This only happens on a
  Windows-side restart. Tested by `test_c_guest_deferred_close_ack`.
- **Restarts.**
  - A new `host_epoch`: the guest drops everything and says HELLO again.
  - A new `guest_epoch` or `guest_state = GONE` (VM reset, kext reload): the host closes everything that guest held.
- **Clock sync.** NTP-style PING/PONG. The host fits a least-squares line through the fastest samples ([`clock.hpp`](../src/wsm-runtime/include/wsm/bus/clock.hpp)),
  which gives the offset and the drift in ppm. It is tested with a 40 ppm synthetic drift and jittered round trips. The guest core keeps the minimum-RTT offset.
  - HID events are delivered with the Windows event time mapped to the Mac clock (`handleReportWithTime`).
  - Camera frames carry the capture time. Audio does not need it: its drift is handled from ring fill levels, see virtual-devices.md.

## Code

| Where | What |
|---|---|
| `src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h`, `wsm_bus_devices.h` | wire contract (C99) |
| `src/wsm-runtime/include/wsm/bus/ring.hpp`, `layout.hpp`, `clock.hpp`, `host_bus.hpp`, `transport.hpp` | host library, pure C++20 (no Windows API): ring, format + region allocator, clock sync, `HostBus` endpoint, `LoopbackTransport` |
| `src/wsm-runtime/include/wsm/bus/win_transport.hpp` | `WinBusTransport`: the named section and events (Windows only) |
| `src/wsm-guest-agent/bus/wsm_bus_ring.c/.h`, `wsm_bus_core.c/.h` | guest C core: rings and control protocol. No allocation; builds in the kext and on Linux. |
| `src/wsm-guest-agent/bus/kext/` | `WsmBus.kext`: `WsmBusPCI` (PCI, MSI/INTx, 1 s safety timer, work-loop gate), `WsmBusUserClient`, `WsmBusHIDDevice`, `build.sh` |
| `src/wsm-guest-agent/bus/wsm_bus_client.c/.h`, `wsm_bus_uc.h` | `libwsmbus` (user space) and the user-client contract |
| `src/wsm-guest-agent/bus/wsmbusctl.c` | `wsmbusctl info / list / echo` |
| `packaging/qemu/wsm-bus/wsm-bus-pci.c`, `add-to-tree.sh` | QEMU device and the script that adds it to the reims QEMU tree (called by `virtio-fs-wsm/0-rebuild-all.sh`) |
| `src/wsm-runtime/include/wsm/devices/window/window_link.hpp`, `src/wsm-guest-agent/window/` | class WINDOW (7): window-mode pictures without ssh ([window-bus.md](window-bus.md)) |
| `tests/bus/wsm_bus_tests.cpp`, `tests/bus/run.sh` | tests (below) |

## What changes in the kexts (backward compatibility)

- **WsmFsClient.kext: nothing.** Not one file in `src/wsm-fs-client` or `src/wsm-fs-kext` was touched, and wsm-fs-pci.c is unchanged.
- **New WsmBus.kext** (`com.wsm.kext.WsmBus`), injected the same way: `inject-kext.sh WsmBus.kext` adds an OpenCore Kernel > Add entry.
  - It matches only PCI 1234:5748. With no bus device in the VM it stays idle.
  - Removing its OpenCore entry removes it completely.
- **Why a second kext instead of a user client in WsmFsClient.** The FS kext has no user client today. Adding one would mean rebuilding and re-injecting the kext that
  holds the Mac's file system, for a feature that has nothing to do with it. A load failure in the new code would then also lose `/Volumes/<drive>`.
- **The user client** (`WsmBusUserClient`, contract in `wsm_bus_uc.h`, version 2) has 11 methods: info, device, descriptor, open, close, map, notify, wait, clock,
  and, for administrators only, balloon and mem-report (adaptive memory, [adaptive-memory.md](adaptive-memory.md)).
  - Device version 2 (revision 0x02) adds the balloon registers. The kext accepts version 1 devices and then has no balloon.
  - Any local user may open it: `coreaudiod`'s helper and the camera extension do not run as root.
  - User processes may only open audio, camera, status and test channels.
  - **HID channels are consumed inside the kext** and become IOHIDDevices, so keystrokes never pass through a user process.
  - `WSMBUS_CHF_GUEST_ROOT_ONLY` channels need an administrator client.
  - `MAP` maps **only that channel's pages** (`IODeviceMemory::withSubRange`), never the control ring or other channels.
  - Mappings are created by the kext (`createMappingInTask`) so they can be revoked (`unmap`) on close, removal or client death. A host-side close
    lingers 1-2 s first, as described in [Closing a channel a process has mapped](#closing-a-channel-a-process-has-mapped).

## Performance expectations (not measured: no VM here)

From the probe numbers:

- A frame write or read is a memcpy plus two atomic stores. At BAR copy speed, a 10 ms stereo float audio period (3.8 KB) is about 1 µs.
- While the consumer polls, latency is about 1 µs. When it sleeps, latency is one interrupt (about 34 µs for doorbell + MSI).
- The kext asks for an interrupt only when it has nothing to do, and the host asks for a doorbell only when its bus thread sleeps.
- `wsmbusctl echo 10000 64` measures the real round trip (p50/p99). Expect tens of µs when idle and under 5 µs when both sides spin.

## Tests (Linux, run by `sh tests/bus/run.sh` and in the Windows CMake build)

`wsm_bus_tests`:

- **Rings:** wrap-around with PAD and implicit skips (20k random frames), credits, drops and `seq` gaps, the wake-up handshake both ways, and corruption (lying lengths,
  impossible counters, 2000 rounds of random bytes under ASan).
- **Layout:** format, allocation, page alignment, release, name truncation, heap exhaustion.
- **Clock:** drift and offset estimation.
- **HostBus** against a minimal C++ guest.
- **On Linux only, with the real guest C core:**
  - full session, refused and accepted opens, data both ways (C guest, C++ host), ping both ways;
  - guest close, removal while open, owner death, host restart (new epoch), guest stop;
  - a hostile table entry rejected by the guest;
  - a threaded C++ producer → C consumer stress run (200k frames with sleep/wake).

## Risks

- **Not compiled for real yet.**
  - QEMU: the device follows wsm-fs-pci's APIs for the same QEMU tree; `memory_region_init_ram_ptr` over a section view is the one new call.
  - Kext: `IODeviceMemory::withSubRange`, `createMappingInTask` and `IOHIDDevice` subclassing are public KPIs. `build.sh` fails on any unresolved or private import.
- **Section name collisions.** QEMU refuses to start the device if the section already exists, for example from a second VM with the same `name=`.
- **Section security.** It lives in `Local\` with the default DACL, so any process of the same user can map it. That is the same trust boundary as wsmd's loopback API and QMP.
- **Cache mode.** BAR1 is mapped write-back first, as WsmFsPCI does, and the mode is reported in `WsmBusBar1Cache`. On a guest where write-back is refused, every ring
  access is uncached: still correct, but slower.
- **A wsmd that dies leaves `host_state = READY`.** Channels stall (audio becomes silence) until wsmd restarts and re-formats with a new epoch. That is acceptable, because wsmd restarts
  itself; a host heartbeat could be added later as a minor protocol bump.
