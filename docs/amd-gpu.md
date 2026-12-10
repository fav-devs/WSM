# Running the Mac VM on an AMD GPU (Radeon RX 5700 / Navi10)

Status: **does not work today; the fault is inside reims-vgpu / metal2vulkan (closed binary), not in WSM.**
Keep the Mac on the NVIDIA card (default). The GPU selection setting below is experimental.

## What was tested
Host: Windows 11, RTX 3060 (10de:2503, driver 610.88) + RX 5700 (1002:731f, AMD proprietary 25.10.30.02, Vulkan 1.4).
`vm.toml [extra_env] MESA_VK_DEVICE_SELECT = "1002:731f"` makes reims-vgpu pick the AMD card
(`device_choice: ... MESA_VK_DEVICE_SELECT names it`). macOS boots and reports "AMD Radeon RX 5700, 8 GB, Metal 3",
but the screen is empty (QEMU console: "Guest has not initialized the display").

## Exact point of failure (REIMS_VGPU_LOG=debug, REIMS_VGPU_TRACE=1)
The very first render pass the guest submits (context 1, command buffer 0x10000000031, pipeline 0x10000000030,
shaders `UberCompositeVertex` / `UberCompositeFragment`, vertex layout stride 24, attrs a0 float2@0, a1 float2@8, a2 @16,
colour format 80) kills the Vulkan device:

```
vkCreateGraphicsPipelines failed: The logical device has been lost
the rt platform's device on AMD Radeon RX 5700 (1002:731f) was lost at vkQueueSubmit2 (ERROR_DEVICE_LOST) ... (rt-device-lost)
device faulted: description "GPU fault", access READ_INVALID 0x203788000 precision 0x1000,
  in no live object / no mapped block / no released range (nearest above: buffer 0x10000000029 at 0x301380000, 0xfdbf8000 bytes away)
buffers bound by the lost command buffer: 0x10000000033, 0x10000000036; useResource/useHeap: none
command buffer ... failed: status 2, code 2 (DeviceLost { in_flight: true })
```
After that "every command buffer fails from here on, and nothing makes the device again": all later command buffers fail
(`DeviceLost { in_flight: false }`, thousands of them) while the guest keeps presenting never-drawn IOSurfaces. That is the
"white band / black" per-window capture and the black VNC console. Setup fails at the first draw, so nothing the guest
does afterwards can render.

So: a GPU page fault, a read from an address that belongs to nothing the runtime knows, caused by the first pipeline that
reads vertex/uniform buffers through GPU addresses. It is not a missing extension (reims-vgpu starts fine, and the device
is created and used), and not out of memory.

## Capability diff the runtime reported (same runtime, same binary)
| | RTX 3060 | RX 5700 |
|---|---|---|
| subgroup (vertex/fragment) | 32, pinnable | **64**, not pinnable |
| compute shared memory | 49152 | 32768 |
| buffer alignment | 64 | 16 |
| present fences / VK_KHR_swapchain_maintenance1 | yes | **no** |
| VK_EXT_pipeline_robustness | yes | **no** |
| VK_KHR_fragment_shader_barycentric | yes | **no** |
| VK_NV_linear_color_attachment | yes | no |
| VK_EXT_shader_stencil_export, custom_border_color, border_color_swizzle | no | yes (used) |
Full lists: `vulkaninfoSDK --json=<n>` diffs; reims-vgpu logs both at INFO (`rt_platform: ...`).
Prime suspects, in order: the 64-wide wave / 16-byte buffer alignment path (a buffer address or offset computed assuming
32 lanes / 64-byte alignment), missing pipeline_robustness (out-of-range reads become faults instead of zeros), and the
AMD proprietary shader compiler (25.10.30.02). These cannot be separated without the metal2vulkan source.

## Workarounds tried / available
* `MESA_VK_DEVICE_SELECT` only chooses the device. No knob in the binary changes the subgroup size, alignment or robustness
  (env names in the exe: REIMS_VGPU_LOG/STRICT/TRACE/RECORD/REFUSED_AIR_DIR/WINDOW*, REIMS_GRAPHICS_POOL_PIECE only).
* REIMS_VGPU_REFUSED_AIR_DIR got no dumps: the shader is not "refused" by translation; the device is lost afterwards.
* VK_DRIVER_FILES / VK_LOADER_DRIVERS_DISABLE break the loader (do not use).
* Hackintosh drive (disk 0, APFS, Patriot 240 GB): needs admin to read, unreadable from Windows. Skipped. Note it would
  not apply anyway: `agdpmod=pikera` etc. patch Apple's own AMD drivers, while this VM runs Apple's paravirtual GPU
  driver and the host side translates Metal to Vulkan.
* Not tested: another AMD driver version (older/newer Adrenalin) or RDNA2+ card, which may or may not fault.

## Upstream
Report to the reims-vgpu / metal2vulkan authors (https://github.com/Nwflower/Reims-Go mentions both). Ready-to-paste text:
[amd-gpu-upstream-issue.md](amd-gpu-upstream-issue.md). Not posted.

## GPU selection setting (experimental)
Settings > Graphics: **Auto** (default, loader order = RTX 3060 here) or a specific adapter. WSM writes
`MESA_VK_DEVICE_SELECT=<vendor:device>` to the VM's `[extra_env]` through `reims-ctl set --env` (empty value removes it),
effective at the next start. UI label: "experimental: AMD may render incorrectly".
* Pure logic: `src/wsm-runtime/include/wsm/gpu_select.hpp` (vendor:device parsing, canonical lowercase form), tested by `tests/wsm_gpu_select_tests.cpp`.
* wsmd: `GET /api/settings/gpu` -> `{selected, active, experimental, running}`; `POST /api/settings/gpu` body `auto` or `1002:731f`.
* The Manager UI picker is not built yet (adapter list would come from DXGI/Vulkan enumeration).

## Restoring
`vm.toml.pre-amd2` = good NVIDIA config; `vm.toml.amd-select` = AMD test config; `vm.toml.amd-diag` = AMD + debug logging.

## wsmd crash inside AMD's Vulkan driver (fixed)
wsmd.exe died twice (WER 1000/1001, 12/9/2026 12:24 AM, `amdvlk64.dll` 32.0.21030.2001 +0x2eea901, c0000409) because
`wsm::core::probe_primary_gpu()` (used by `/api/system` through `probe_host_system`, the provisioner and `wsm doctor`)
called `vkCreateInstance` in-process, which loads every installed Vulkan driver including AMD's.
Now the Vulkan probe runs in a short-lived child (the same exe as `--wsm-vk-probe <result file>`, handled first thing in
`wsmd`'s and `wsm`'s `main` via `run_vulkan_probe_child`), killed after 8 s; no handles are inherited. A driver crash costs
one failed probe (`vulkan_supported=false`), not the daemon. The adapter list for the picker comes from DXGI only
(`list_gpu_adapters`). Test: `wsm_vk_probe_tests` (round trip + crash via `WSM_TEST_VK_PROBE_CRASH`).
Watchdog: while the Manager window is open it restarts a wsmd that was up and vanished (checked every 5 s, at most 3 times a
minute). Without the Manager open nothing restarts wsmd; QEMU keeps running meanwhile.
Any new in-process Vulkan use in wsmd must go through the child.

## Update: this is a known upstream bug, fixed after our runtime was built
The same fault (`READ_INVALID 0x203788000`, device lost at the first blit+render pass, deterministic) is steelbrain/reims-vgpu
issue #173 (RX 6600 XT, open) and is the family of #207/#216. The upstream fix is in metal2vulkan commit `7a066a4b8`
(2026-12-04, "a load made where the program did not run it is checked in the address form") with `79f6ae14e` and `74fa016ca`:
a hoisted/speculated load of a constant reference at a fixed offset is read by every thread, and with the reference unbound
or short it read past the nil buffer's 64 KiB: "a GPU fault where a mapping ends". The previous bound form is contained by
robust buffer access; the device-address form was unchecked, which AMD's compiler makes fatal.
Our runtime pins metal2vulkan `0b0ac58eb` (2026-11-27), 1815 commits before that fix. The upstream nightly
`2026-12-09.e32ef4a` (reims-vgpu e32ef4a, metal2vulkan ff9c913fa) contains all three.
Note the newer reims-ctl has `reims-ctl set <vm> --gpu auto|N|name` itself, and needs matching guest kexts: run
`reims-ctl update-opencore` (the OpenCore image holds the guest driver).
**Verified on this PC (2026-12-09):** the nightly QEMU (reims-vgpu e32ef4a, metal2vulkan ff9c913fa) booted the real macOS disk on the
RX 5700 with a rebuilt OpenCore image (`reims-ctl update-opencore`, new guest kexts + ROM) and `--gpu` set to the AMD card:
zero `device lost` / `faulted` lines in the log (docs/amd-nightly-test-qemu.log), macOS reports "AMD Radeon RX 5700, Metal 3", ssh up,
and the desktop renders (docs/media/amd-nightly-desktop.png, a QMP screendump). So the fix is a newer runtime, not a WSM change.
To ship it: rebuild WSM's QEMU from newer reims-vgpu/qemu sources with WSM's patches (QEMU-SOURCES.txt) and update the guest
OpenCore image; the NVIDIA path must be re-tested with the same build.

## Rebuilt WSM QEMU on the newer stack: clone tests (2026-12-10)
Build: reims-vgpu e32ef4a + vendor/qemu e887a6a + WSM patches (packaging/patches/e887a6a/) + wsm-fs-pci + wsm-bus-pci (balloon=);
metal2vulkan ff9c913fa + vk-incomplete patch. QEMU 11 moved `hw/boards.h` to `hw/core/boards.h` (wsm-bus-pci.c needed that edit).
On a flattened clone of the Mac (never the real disk), opencore rebuilt with reims-ctl e32ef4a `update-opencore`, WsmFsClient.kext
re-injected from the old image (config.plist Kernel>Add entry; ReimsGraphics/RgfxGate/Graft are the new ones):
* RX 5700: boots to desktop, "AMD Radeon RX 5700, 8 GB, Metal 3", zero device-lost; wsm-fs mounts at /Volumes/Windows and reads files (13 MB in 0.45 s cold).
* RTX 3060, same build: boots and renders, zero faults.
* Host cost of the clone's qemu (one core = 100%): ScreenSaverEngine 45 s / idle 30 s: AMD 157% / 58%, RTX 3060 166% / 43%.
  GPU-engine counters are not comparable across vendors (NVIDIA per-pid ~0%, AMD ~110% even idle).
* Not tested: wsm-bus balloon (WsmBus.kext could not be built in the clone: Xcode 26.5 there fails its plug-in scan, "Scanning for plug-ins
  failed" in xcodebuild, and the Command Line Tools SDK lacks IOKit/hid/IOHIDPrivateKeys.h); frame times; the real Mac.
Gotcha: kext/build.sh expands its globs relative to the CWD: run it from src/wsm-guest-agent/bus.

## Adaptive memory (wsm-bus-pci balloon) on the new stack: clone tests (2026-12-10)
WsmBus.kext (parent's build) injected into the clone's OpenCore, wsmg 0.3.0 installed (build with DEVELOPER_DIR=/Library/Developer/CommandLineTools:
Xcode's xcodebuild fails its plug-in scan in the clone, but not on the real Mac), `wsmg memory dry-run` works (balloon_mode off, would give back 1.4 GB of 5).
`wsmg memory enable` (wsm-memd as a LaunchDaemon, survives reboots):
* balloon=off: stable, memd tracks use, nothing is given back.
* balloon=discard (RX 5700 and RTX 3060 alike): the guest hangs about 80-90 s after boot, when memd's first shrink starts (ssh "banner exchange" timeouts,
  CPUs spinning in the kernel, black screen, no GPU fault in the log, QEMU working set unchanged). Reproduced three times; power-cycling the clone recovers it.
* balloon=decommit: no hang over 4 minutes, memd moves its balloon up to 1 GB ("given back 1.0 GB") but "Windows freed 0.0 GB" and the QEMU working set
  does not drop (5.77 GB before and after), i.e. nothing is released.
Likely cause (not proven): the guest RAM is `memory-backend-ram,share=on`, which reims-vgpu needs (a shared section the GPU maps); DiscardVirtualMemory/VirtualFree on a
section view is not the private-page release the design assumes (docs/adaptive-memory.md line 127 lists exactly this as unknown). So: do not enable adaptive memory on this stack yet.
Not run: memd kill/recovery and reboot-under-balloon (no memory was ever released), frame-time traces.
Deployment scripts: packaging/qemu/real-mac-amd/ (deploy.ps1, rollback.ps1, both with -DryRun; not run for real).

## Liquid Glass and GPU acceleration, both GPUs (2026-12-10)

Clone VM (macOS 26.7.3, Metal 3), `balloon=off`, same QEMU build, Reduce Transparency switched off by hand in System Settings (WSM turns it on at setup, `wsm-trim.sh`, so the live blurs are off by default; the setting is protected from ssh).

| | RTX 3060 (10de:2503) | RX 5700 (1002:731f) |
|---|---|---|
| Guest sees | "AMD - GeForce RTX 3060", Metal 3, 12 GB | AMD Radeon RX 5700, Metal 3, 8 GB |
| Liquid Glass (tinted banner, translucent window rim, menu bar picking up the wallpaper) | renders | renders, identical look |
| Host GPU 3D engine, idle | 0% | 0.2% |
| Host GPU 3D engine, Mission Control animation | 2.6% avg, 6.4% peak | 1.0% avg, 2.9% peak |
| Device lost / faults in the QEMU log | none | none (only metal2vulkan precision notes) |

So both are hardware accelerated and Liquid Glass works on both when Reduce Transparency is off. Screenshots are not committed (they show the account name).

## Idle load fix (window watcher)

The window reporter that `window_streamer.cpp` runs in the guest (`osascript -l JavaScript`) polled `CGWindowListCopyWindowInfo` 20 times a second forever, and JXA cannot use an autorelease pool, so the process grew (737 MB after 2.6 h). It now slows to 5 polls a second once the window set has been still for 2 s and returns to 20/s when a window changes; the clipboard check is time based (300 ms). Measured in the guest: 4-5 lines/s, 0.6% CPU, 17 MB at start. Needs a wsmd rebuild and a guest restart of the watcher (next Mac start) to take effect; I did not replace the installed binaries.
