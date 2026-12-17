# macOS 27 (experimental)

WSM 0.2.7 and 0.2.8 (upstream, mxhm11cr/WSM) build macOS 27 from a running macOS 26 with Liberator's kit
(nullmoth, PolyForm Noncommercial 1.0.0). This fork carries that build. It is driven differently here:

- Every step inside macOS runs through the guest payload: `wsmg macos27 build STEP | status STEP | log STEP |
  remove-26 [--apply] | tune` ([guest-bundle.md](guest-bundle.md)). The scripts are the payload's own copies of
  `src/wsm-guest/macos27`; WSM no longer copies loose scripts into `~/Library/Caches/WSM` and runs them with `sudo`.
- You start and follow it with `wsm macos27` or in the Manager (Settings > macOS 27), not in the web Manager, which
  this fork does not have.

## Starting and following it

```
wsm macos27                          the build's state: step N of 14, its label, the last log line
wsm macos27 build --accept-license   start it (or carry on from the step it stopped at)
wsm macos27 watch [--every S]        print each change until it ends (Ctrl+C leaves it running)
wsm macos27 --json                   GET /api/macos27/build as it is
wsm macos27 check                    which macOS versions the disk has (changes nothing)
wsm macos27 remove-26 --yes          delete macOS 26 once 27 works (cannot be undone)
wsm macos27 license                  open Liberator's license
```

The API under it: `GET/POST /api/macos27/build` (POST body `{"confirm":true,"license":true}`), `GET
/api/macos27/status`, `POST /api/macos27/check`, `POST /api/macos27/remove-26` (`{"confirm":true}`), `POST
/api/macos27/license`. The Manager's section shows the same state every 10 s and has Build and License buttons;
"Remove macOS 26" is only in the CLI, on purpose.

The build keeps its step in `runtime\config\macos27-build.json` and carries on by itself after a restart of
macOS, WSM or Windows (while `runtime\config\macos27-building` exists). Meanwhile idle pause and shutdown, WSM
updates and restore points wait for it.

## The steps

| # | Step | Where | What |
|---|---|---|---|
| 1 | preflight | Windows + Mac | macOS 26 set up, GPU acceleration on, 100 GiB free on the runtime's drive, the Mac's `wsmg` has `macos27`, and **35 GB free inside macOS 26** (`wsmg macos27 build space`) |
| 2 | workdisk | Windows | shut down, keep 26's OpenCore image as `opencore-recovery.qcow2`, add `wsm27-work.qcow2` (120 GiB, sparse) |
| 3-12 | prepare, sip, fetch, collections, stage, laydown, install, fixconfig, data, activate | Mac (`wsmg macos27 build`) | format the work disk, relax SIP (restart), download Liberator and the 27.2 KDK, build 27's kernel collections, download the IPSW and lay 27 down next to 26, install the kit, WSM's GPU changes, user/SSH/auto-login in 27, make 27's OpenCore config the active one |
| 13 | firstboot | Windows | restart into 27 (slow the first time: up to an hour on a hard disk) |
| 14 | finish | Mac + Windows | `wsmg macos27 tune` (or the copy the data step put in 27's `/Library/WSM` while 27 has no payload yet), then remove the work disk |

## Space

- **On the runtime's drive:** preflight wants 100 GiB (107 GB) free, counting an existing work disk. The peak is
  about 90-95 GB: the work disk grows to 50-55 GB (Liberator, the KDK while it unpacks, the 25.6 GB IPSW, the
  unpacked system) and `disk.qcow2` grows by 25-35 GB for 27's volumes. The work disk is deleted at the end.
- **Inside macOS 26:** 27 is laid down in the same APFS container as 26, and Liberator's laydown needs 35 GB free
  there (45 or more is better: 27 grows to about 32 GB with use). The `space` step checks this at the start; before,
  a smaller disk failed at laydown, hours in. If macOS has less, free space in it, or grow the disk by hand: shut the
  Mac down, `qemu-img resize disk.qcow2 +40G` (in `runtime\reims-ctl\qemu\current\bin`), then in macOS `diskutil
  repairDisk` on the disk and `diskutil apfs resizeContainer <container> 0`.
- "Remove macOS 26" frees about 60 GB inside macOS and then compacts the image (not with restore points).

## Displays on macOS 27

With four heads on the GPU device (`displays=4,connected=...`) macOS 27's drivers gave display 0 a 1744x984 screen.
WSM therefore makes a macOS 27 runtime's device with one display (`REIMS_ONE_DISPLAY_DEVICE=1` for reims-ctl;
`packaging/patches/reims-ctl-wsm.patch`). That device has no head 1-3, so on macOS 27 **window mode's canvas display
and the extra Mac displays stay off** (Settings shows them, they do nothing). macOS 26 runtimes keep the four heads.
A runtime counts as macOS 27 from the build's workdisk step on (`opencore-recovery.qcow2` exists) or once a check
reported 27.

## Before you start: a copy, and going back

The build never writes to 26's System and Data volumes: 27 gets its own volume group and its own OpenCore config,
and 26's config stays in `EFI/OC-26` and in `opencore-recovery.qcow2`.

- A full copy (`wsm snapshot clone`) needs the image's size again, about 100 GB: not next to the build on a drive
  with ~103 GB free. `wsm snapshot export` to another drive works. A restore point (`wsm snapshot create`) is cheap,
  but it covers `disk.qcow2`, `OVMF_VARS.fd` and `opencore.qcow2` only, and grows with the build.
- Also copy `vm.toml`, `OVMF_VARS.fd` and the OpenCore image `vm.toml` names under `[q35] opencore` (the new
  reims-ctl can switch it to `opencore.img` when it updates the guest kexts).

To go back to macOS 26 when the build fails or 27 is not usable:

1. Shut the Mac down (`wsm stop`). Delete `runtime\config\macos27-build.json` and `macos27-building` (else the
   build resumes at the next start of WSM) and `runtime\reims-ctl\vms\wsm-default\wsm27-work.qcow2`.
2. Put back `OVMF_VARS.fd` and the OpenCore image you copied, or point `[q35] opencore` in `vm.toml` at
   `opencore-recovery.qcow2` (26's config). 26 is OpenCore's first entry there and starts.
3. Delete `opencore-recovery.qcow2` and `runtime\config\macos27.json` once 26 runs again, so WSM treats the runtime
   as macOS 26 (four display heads, canvas display).
4. Optionally, in 26: delete the two "macOS 27" volumes (`diskutil apfs deleteVolumeGroup`) and
   `/System/Volumes/Preboot/<group>/System/Library/CoreServices/.contentVisibility`.

Never run `remove-26` before 27 has been used for a while: it is the one step that cannot be undone.

## The GPU stack it needs

macOS 27 needs WSM 0.2.8's GPU stack (it fixes 27's black Liquid Glass and window corruption): reims-vgpu 26fbaaa67,
its QEMU c143c2f437 and metal2vulkan 2b45a18b5, with the patches in `packaging/patches` (`QEMU-SOURCES.txt` lists
them). None of it is in this repository as source or binary; the GPU option ROM and the guest GPU kexts are prebuilt
in reims-vgpu and embedded into reims-ctl.exe, which writes them to `runtime\reims-ctl\prebuilt` at a VM start.

- Build it with `scripts/build-reims-vgpu.ps1` (MSYS2 CLANG64 and rustup `x86_64-pc-windows-gnullvm`, not MSVC)
  after preparing `upstream\reims-vgpu` and `upstream\metal2vulkan-wsm`, or with
  `packaging/qemu/virtio-fs-wsm/0-rebuild-all.sh`, which also adds this fork's QEMU devices (wsm-fs-pci,
  virtio-fs-wsm, wsm-probe-pci, wsm-bus, wsm-uvc, wsm-bt).
- Upstream's `WSM-0.2.8-win64.zip` has a usable QEMU folder (without this fork's devices) but its reims-ctl.exe
  makes every one-display VM `displays=1`, which stops a macOS 26 runtime with the canvas display from starting.
  Use this fork's reims-ctl.
