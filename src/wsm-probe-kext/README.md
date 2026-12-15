# WsmProbe.kext: experiments 2 and 3 (round-trip floor, bulk path)

Measurement only. It answers the question from `docs/handoff-native-fs-kext.md` section 6: is the ~0.25-0.3 ms per request that
Apple's `AppleVirtIOFS` shows on this VM a guest interrupt / VM-exit cost (which our own driver can avoid by polling shared
memory), or something we cannot fix from the device side? It also measures how fast the guest can copy out of a host-RAM BAR
(the planned zero-copy data window).

| Piece | Path |
|---|---|
| QEMU device `wsm-probe-pci` (PCI 1234:5746) | `packaging/qemu/virtio-fs-wsm/wsm-probe-pci.c` |
| Guest kext `com.wsm.kext.WsmProbe` (class `WsmProbe`, matches `IOPCIPrimaryMatch 0x57461234`) | this directory |

## How it works

The device has three BARs: BAR0 = 4 KiB of registers (every access is a VM exit into QEMU userspace), BAR1 = a 4 KiB host-RAM
page (guest accesses never exit), BAR2 = 64 MiB host RAM (64-bit, prefetchable). Interrupt: MSI when the guest enables it,
otherwise legacy INTx pin A (level, acked through `IRQ_ACK`). The register map is in the header comment of the device source.

At `start()` the kext enables memory decoding and bus mastering, maps BAR0 uncached, checks the ID register (`'WFPR'`),
installs an `IOFilterInterruptEventSource` on the MSI interrupt index if the provider has one (else index 0 = INTx), and starts a
kernel thread. After 2 s the thread runs, in order (all timings `mach_absolute_time`, converted with `clock_timebase_info`):

| # | Test | What is on the measured path |
|---|---|---|
| (5) | 100k reads of BAR0 `ID` | one VM exit to QEMU userspace and back (WHPX has no in-kernel MMIO fast path) |
| (1) | 20k `DOORBELL` writes with `CTRL.bit1`: thread sleeps until the interrupt | exit + QEMU raises MSI/INTx + guest interrupt delivery + filter + work-loop thread + wakeup of our thread. `(1a)` is doorbell -> filter-routine entry only |
| (2) | 100k `DOORBELL` writes, spin on `BAR1+128` (doorbell echo) | one MMIO-write exit, no interrupt (the echo is done synchronously inside the exit); BAR1 mapped uncached and write-back |
| (3) | 100k writes of `REQ_SEQ` to `BAR1+0`, spin on `RSP_SEQ` at `BAR1+64` while a QEMU host thread polls BAR1 | no exit, no interrupt: pure cross-core cache-line ping-pong between a vCPU and a host thread; uncached and write-back |
| (4) | `FILL` 16 MiB (1 MiB for uncached), then `memcpy` BAR2 -> kernel buffer and back, repeated up to 1 s each | guest copy bandwidth from/to the host-RAM BAR, for BAR2 mapped write-back, write-combine, write-through and uncached; the first copy is verified byte by byte |

Every wait is bounded: a missing device response aborts that test after 5 s (it reports `ABORTED`), and a slow but working test
is cut off after 20 s with the samples taken so far. The kext never touches anything but its own device. `stop()` waits for the
thread, turns the device's polling and interrupt off and unmaps everything.

## Build (compile + inspect only)

```bash
bash src/wsm-probe-kext/build.sh [output dir on Windows]     # from Git Bash on the host
```

It copies the sources to `/tmp/wsmprobe-build` on the guest (`ssh wsm`), compiles with `xcrun clang++ -mkernel -fapple-kext`,
links with `-Xlinker -kext -lkmodc++ -lkmod -lcc_kext`, checks that every undefined symbol resolves against the installed kernel
collection (`kmutil libraries`; `kextlibs` finds no libraries on macOS 11+ because the KPI kexts ship without binaries), and
copies `WsmProbe.kext` back. It never loads anything, uses no sudo and writes nothing outside `/tmp/wsmprobe-build`.

## How it will be run (dev VM only)

1. QEMU: the patched build (`packaging/qemu/virtio-fs-wsm/0-rebuild-all.sh` adds `wsm-probe-pci.c` to `hw/virtio/meson.build`)
   with `-device wsm-probe-pci` added to the **dev VM** command line (`devvm.ps1`, section 7 of the handoff: overlay disk, a copy of
   `opencore.qcow2`, ports 2223 / VNC :16). Never the real VM.
2. Inject `WsmProbe.kext` into the dev VM's OpenCore copy: `EFI/OC/Kexts/WsmProbe.kext` plus a `Kernel > Add` entry
   (`BundlePath WsmProbe.kext`, `ExecutablePath Contents/MacOS/WsmProbe`, `PlistPath Contents/Info.plist`, `Arch x86_64`,
   `Enabled true`, `MinKernel 25.0.0`), the same way `Graft.kext` / `ReimsGraphics.kext` are added.
3. Boot the dev VM. About 2 s after the driver attaches the thread starts; the whole run takes roughly 10-40 s (more if a path is slow).

## Reading the results

```bash
ssh -p 2223 wsm@127.0.0.1 'ioreg -l -w0 | grep -A0 WsmProbeResults'     # the whole report, one property, "\n"-separated
ssh -p 2223 wsm@127.0.0.1 'log show --last 10m --predicate "sender == \"WsmProbe\"" | grep WsmProbe'
```

The property is updated after every line, so a partial report is visible while it runs and after a test aborts. The report ends
with `--- done` and the device counters (doorbells, polling-thread echoes, interrupt mode, interrupts seen). Lines look like
`(3) shared-memory polling round trip [writeback]: n=100000 min=0.180 med=0.250 p99=1.900 max=... mean=... ` (microseconds).

## What each number decides

* **(5) MMIO read = the price of one exit.** If this is tens of microseconds, every doorbell (and every INTx ack) is expensive
  under WHPX; the device source tree confirms WHPX has no ioeventfd/irqfd, so each exit goes to QEMU userspace.
* **(1) doorbell + interrupt round trip vs (5)/(2).** `(1) - (2)` is the interrupt cost (injection + guest interrupt path +
  thread wakeup); `(1a)` separates delivery from the IOKit work-loop/thread wakeup. If `(1)` is near 250-300 us, the floor seen
  with AppleVirtIOFS is the doorbell/interrupt path itself (fixable by our driver polling). If `(1)` is far below that (say
  < 50 us), the 0.3 ms is in AppleVirtIOFS / VFS / the FUSE path, not the transport, and polling alone will not fix it: our own
  file-system client with big requests and caching is what matters.
* **(3) polling round trip.** If this is single-digit microseconds while `(1)` is hundreds, the ring design with brief guest
  polling (idea 3 in the handoff) is worth building: small metadata requests (stat/lookup) could reach >= 100k/s uncached.
  Uncached vs write-back shows whether the ring must be mapped cacheable (it should be: x86 keeps it coherent with the host).
* **(4) bulk GB/s.** Target >= 1 GB/s for read (BAR2 -> kernel buffer) with the write-back mapping. If only write-back reaches it
  and uncached is ~100x slower, the data window must be mapped cacheable (fine: it is plain host RAM). Write-combine is the
  expected best mode for guest -> host writes.

## Known limits

* Only one probe device is supported (the sample buffers are global).
* Spinning tests run with preemption enabled: the median is robust, p99/max include scheduler noise.
* Test (2) measures an MMIO-write exit, not an asynchronous host round trip: the device echoes inside the exit.
* `IOPCIDevice` is marked deprecated ("Use PCIDriverKit") in the 26.x SDK but still links and resolves; the kext builds with
  `-Wno-deprecated-declarations`. `setBusMasterEnable` is deprecated in favour of `setBusLeadEnable` (used here).
