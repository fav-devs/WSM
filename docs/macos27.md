# macOS 27 (experimental)

WSM 0.2.7 to 0.2.9 (upstream, mxhm11cr/WSM) build macOS 27 from a running macOS 26 with Liberator's kit
(nullmoth, PolyForm Noncommercial 1.0.0). This fork carries that build. It is driven differently here:

- Every step inside macOS runs through the guest payload: `wsmg macos27 build STEP | status STEP | log STEP |
  ipsw | apps start GB | apps status | remove-26 [--apply] | tune` ([guest-bundle.md](guest-bundle.md)). The scripts are the payload's own copies of
  `src/wsm-guest/macos27`; WSM no longer copies loose scripts into `~/Library/Caches/WSM` and runs them with `sudo`.
- You start and follow it with `wsm macos27` or in the Manager (Settings > macOS 27), not in the web Manager, which
  this fork does not have.

## Starting and following it

```
wsm macos27                          the build's state: step N of 14, its label, the last log line
wsm macos27 build --accept-license   start it (or carry on from the step it stopped at)
wsm macos27 watch [--every S]        print each change until it ends (Ctrl+C leaves it running)
wsm macos27 --json                   GET /api/macos27/build as it is
wsm macos27 switch 26|27             start that macOS from now on; follows it until it is up
wsm macos27 apps                     copy macOS 26's apps into 27 again (WSM does it once by itself)
wsm macos27 check                    which macOS versions the disk has (changes nothing)
wsm macos27 remove-26 --yes          delete macOS 26 once 27 works (cannot be undone)
wsm macos27 license                  open Liberator's license
```

The API under it: `GET/POST /api/macos27/build` (POST body `{"confirm":true,"license":true}`), `GET
/api/macos27/status`, `POST /api/macos27/check`, `POST /api/macos27/remove-26` (`{"confirm":true}`), `POST
/api/macos27/license`, `POST /api/macos27/switch` (`{"confirm":true,"to":"26"}` or `"27"`), `POST
/api/macos27/apps`. `GET /api/macos27/build` also has `job` (`build`, `apps`, `to26`, `to27`), `job_error`, `on26`,
`can_go_26` and `apps`. The Manager's section (Settings > macOS 27) shows the same state every 10 s and has Build,
License, "Go back to 26" / "Switch to 27" and "Bring apps"; "Remove macOS 26" is only in the CLI, on purpose.

If the 25.6 GB download from Apple keeps stopping, download the restore image the error names with a browser into
Windows' Downloads folder and carry on: WSM copies it into the work disk (`wsmg macos27 ipsw` says whether it is
wanted), and Liberator's kit checks its SHA-256 as usual.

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
This follows the system that **starts now**, at each start: after a switch to 26 the four heads and the canvas display
are back, after a switch to 27 there is one display. What decides it (`wsm/opencore_switch.hpp`), in this order:

1. `[q35] opencore` in `vm.toml` names `opencore-27.*`: macOS 27. It names `opencore-26.*` or `opencore-recovery.qcow2`,
   or another name with the marker `macos26-active` in the VM folder: macOS 26.
2. `opencore-recovery.qcow2` exists: macOS 27, unless the build has not reached its `activate` step yet.
3. The last report in `runtime\config\macos27.json`.

## Switching between macOS 26 and 27

Both systems stay on the disk; WSM changes only which OpenCore image `vm.toml` starts:

```bash
wsm macos27 switch 26
```

```bash
wsm macos27 switch 27
```

or Settings > macOS 27 in the Manager. WSM shuts the Mac down properly, keeps the active image as
`opencore-27.*` (or `opencore-26.*`), points `vm.toml` at the other one, writes or removes `macos26-active`, starts the
Mac and checks over SSH that the right system came up. If it did not, WSM goes back to the one that worked and says
so. macOS 27 needs GPU acceleration, so switching to it is refused with compatible graphics.

A runtime that was taken back to 26 **by hand** (the older steps below) can switch too: `opencore-27.qcow2` (or `.img`)
and `macos26-active` in the VM folder are enough. `opencore-recovery.qcow2`, `macos27.json` and `macos27-build.json`
may be gone; WSM writes what it needs. "Build" is refused there, because 27 is on the disk already.

## macOS 26's apps in 27

27 starts with an empty Applications folder. Once it runs and has WSM's tools (`wsmg`), WSM copies the apps it does not
have from 26, with their own settings, once: `wsmg macos27 apps start GB` mounts 26's Data volume read-only and never
replaces anything in 27. 10 GB stay free inside macOS and 30 GB on the runtime's drive. Not copied: the keychain (sign
in to the apps again), background services installed by packages, and documents. The result is in
`runtime\config\macos27-apps.json`, in the Manager and in `wsm macos27`; `wsm macos27 apps` does it again.

## Before you start: a copy, and going back

The build never writes to 26's System and Data volumes: 27 gets its own volume group and its own OpenCore config,
and 26's config stays in `EFI/OC-26`, in `opencore-recovery.qcow2` and, after a switch, in `opencore-26.*`.

**To go back to macOS 26, use the switch** (`wsm macos27 switch 26`, or Settings > macOS 27): it keeps 27 on the disk and
undoes itself when 26 does not start. It works as soon as 27 has been made active, also when 27's first start failed
(the build then says so).

- A full copy (`wsm snapshot clone`) needs the image's size again, about 100 GB: not next to the build on a drive
  with ~103 GB free. `wsm snapshot export` to another drive works. A restore point (`wsm snapshot create`) is cheap,
  but it covers `disk.qcow2`, `OVMF_VARS.fd` and `opencore.qcow2` only, and grows with the build.
- Also copy `vm.toml`, `OVMF_VARS.fd` and the OpenCore image `vm.toml` names under `[q35] opencore` (the new
  reims-ctl can switch it to `opencore.img` when it updates the guest kexts).

Only when WSM itself can't do it (the switch reports an error, or `wsmd` does not run), by hand:

1. Shut the Mac down (`wsm stop`). Delete `runtime\config\macos27-build.json` and `macos27-building` (else the
   build resumes at the next start of WSM) and `runtime\reims-ctl\vms\wsm-default\wsm27-work.qcow2`.
2. Put back `OVMF_VARS.fd` and the OpenCore image you copied, or point `[q35] opencore` in `vm.toml` at
   `opencore-recovery.qcow2` (26's config). 26 is OpenCore's first entry there and starts.
3. Keep 27's image as `opencore-27.qcow2` in the VM folder and make an empty file `macos26-active` next to it: WSM then
   treats the runtime as macOS 26 (four display heads, canvas display) and can switch to 27 later. Keep
   `opencore-recovery.qcow2` too.
4. Only to give 27 up for good, in 26: delete the two "macOS 27" volumes (`diskutil apfs deleteVolumeGroup`) and
   `/System/Volumes/Preboot/<group>/System/Library/CoreServices/.contentVisibility`.

Never run `remove-26` before 27 has been used for a while: it is the one step that cannot be undone.

## The GPU stack it needs

macOS 27 needs WSM 0.2.8's GPU stack (0.2.9 did not change it; it fixes 27's black Liquid Glass and window corruption): reims-vgpu 26fbaaa67,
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
