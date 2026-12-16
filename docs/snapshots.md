# Snapshots, restore points and clones

WSM can save the Mac exactly as it is (a **restore point**), go back to it later, and copy the Mac to a second
Mac (a **clone**) for experiments. All of it works on the Mac's disk image while the Mac is **shut down**.

The **Snapshots** page of the Manager, `wsm snapshot ...` / `wsm clone ...` on the command line, and
`/api/snapshots` on the daemon (`127.0.0.1:17421`) all drive the same code (`SnapshotManager`,
`src/wsm-runtime/src/restore_manager.cpp`; pure logic in `include/wsm/restore_points.hpp`).

## Design

### Internal qcow2 snapshots, not an overlay chain

The Mac's disk is `runtime\reims-ctl\vms\wsm-default\disk.qcow2`, started by reims-ctl from `vm.toml`.
Two designs were weighed:

| | Internal snapshots (`qemu-img snapshot -c/-a/-d`) | External overlay chain (`qemu-img create -b ...`) |
|---|---|---|
| Image after the operation | still one `disk.qcow2` | base + overlay files; `vm.toml` keeps pointing at one name |
| Create | metadata only, ~0.2 s on a 1.5 GB image, a few seconds on 48 GB | rename + tiny overlay |
| Restore | rewrites the active L1/refcount tables: ~2 s per 1.5 GB of data, expected about a minute at 48 GB | delete overlay, make a new one |
| Delete any point | `snapshot -d`, any order | middle layers need `commit`/`rebase` (slow, risky) |
| Existing features | Copy (template save), Free up space, clone keep working | all of those break or need chain-aware rewrites; deep chains slow every read |
| Crash safety | operation is idempotent; qcow2 refcounts keep the image consistent | multi-file renames |

**Chosen: internal snapshots.** The base disk is never renamed, replaced or deleted by any restore-point
operation, so "never delete the base disk" holds by construction. Only tags named `wsm-########` are ever
listed, restored or deleted; a snapshot someone made by hand is left alone.

### Firmware and OpenCore (they matter, so they are saved)

`OVMF_VARS.fd` (UEFI NVRAM: boot entries, macOS's startup disk) and `opencore.qcow2` (the boot loader) belong
to a disk state: restoring a disk with a later NVRAM can fail to boot after a macOS update. Each restore point
therefore stores copies in `restore-points\wsm-########\` (about 6 MB) and restoring puts them back through
temp-file + rename. `OVMF_CODE.fd` is read-only firmware and is not copied.

### Live (running) snapshots: not supported

- A RAM snapshot (`savevm`) is impossible: the GPU device `reims-graphics-pci` registers a migration blocker
  (see `runtime_host.hpp`).
- A crash-consistent disk-only snapshot with QMP `blockdev-snapshot-sync` would redirect writes to an overlay
  that `vm.toml` (which names `disk.qcow2`) does not know about; the next start would open the old base and the
  Mac would lose everything since. It could be made safe but the risk to the only copy of an Xcode Mac is not
  worth it, so there is no live mode and no setting for it. Every operation refuses while QEMU is running
  (checked by WSM, and again by qemu-img's own write lock). The UI offers "shut down first" instead (below).

### Safety rules

- **Free space.** The Mac's disk grows as it changes data a restore point still needs. Creating a restore point
  or clone is refused unless the drive keeps a reserve (default 8 GB, configurable) afterwards. A clone needs the
  disk's allocated size plus the reserve. Restore needs ~256 MB scratch.
- **Size estimate.** Each point shows how much the disk image has grown since it was taken (an upper-bound
  estimate: `file size now - file size at creation`). Deleting a point frees space *inside* the image; it
  returns to Windows only after **Free up space**.
- **Retention.** At most N automatic points are kept (default 3, "All" allowed); the oldest automatic ones are
  deleted when a new one is made. Your own (manual) points are never deleted automatically. Restoring never
  trims the point just restored.
- **Journal.** Every operation first writes `runtime\config\restore-journal.json` (written to a temp file and
  renamed). All steps are idempotent: `snapshot -c` is skipped when the tag already exists, `-a` and `-d` can be
  repeated, the sidecar copy is rebuilt, the index is rewritten atomically. `wsmd` calls `recover()` at
  start-up and finishes or cleans up whatever a crash left. While the journal exists the Mac refuses to start
  (`RuntimeHost::ensure_running`). If recovery can't finish, the Mac stays stopped and Settings says so; as a
  last resort delete `runtime\config\restore-journal.json` yourself.
- **Safety point before restore.** Restoring first saves today's state as "Before restore" (automatic) so a
  restore can be undone. No room for it: the restore is refused unless `--no-safety` / skip is chosen.
- **Free up space vs. restore points.** Compacting rewrites the image with `qemu-img convert`, which drops
  internal snapshots. It is refused (API 409, no silent shutdown) while any restore point exists.
- **Browser safety.** Every endpoint needs the API token ([architecture.md](architecture.md#talking-to-wsmd)), and the mutating ones also reject requests with a foreign `Origin` header.

## Automatic restore points

| When | Setting | Notes |
|---|---|---|
| Before a WSM update (`/api/update/install`) | Before WSM updates (on) | taken after the clean shutdown the update does anyway; failure never blocks the update |
| Before the repair action (`/api/setup/repair`) | Before repairs (on) | repair normally runs on a running Mac: then it is skipped and the response says `restore_point: "skipped_running"` |
| Before restoring another point | Safety point (on) | |
| Resource-profile changes | no restore point | |

Updates made *inside* macOS (Software Update, Xcode) can't be intercepted: make a restore point first.

## Clones and the active Mac

`wsm clone <name> [--from <id>]` / **Clone** copies the disk with `qemu-img convert` (flattened, zstd-compressed by
default, with progress) into `vms\wsm-clone-<name>.partial`, copies firmware/OpenCore, rewrites `vm.toml`
(`name`, the absolute QMP socket paths, a new random `52:54:00:xx:xx:xx` MAC, a free SSH port starting at 2223),
checks the copy and only then renames the folder. A clone starts with no restore points. `--from` clones the
state of a restore point (including its firmware files). The source is read-only throughout.

Much of `wsmd` assumes one VM named `wsm-default` (window streamer, QMP socket, USB, provisioner, SSH port
lookup). Rather than parameterise all of it, **the active Mac is whatever folder is called `wsm-default`**.
`wsm vm activate <dir>` / **Make active** swaps folders (Mac off, journaled):

1. `wsm-default` -> `wsm-clone-<its label>` (its label, default "Original Mac", lives in `wsm-vm.json`),
2. `wsm-clone-<chosen>` -> `wsm-default`,
3. both `vm.toml` files get `name` and socket paths rewritten.

Restore points travel with their folder. Only the active Mac runs; two Macs can't run at once (they would also
share the VNC display `:15`).

## CLI

```
wsm snapshot list
wsm snapshot create [--name N] [--notes T] [--shutdown]
wsm snapshot restore <id> [--no-safety] [--shutdown]
wsm snapshot delete <id> [--shutdown]
wsm clone <name> [--from <id>] [--no-compress] [--shutdown]
wsm vms
wsm vm activate <dir> [--shutdown]
```
`--shutdown` shuts the Mac down cleanly first (otherwise a running Mac is an error). Commands follow the job to
the end and print progress.

## Daemon API

| | |
|---|---|
| `GET /api/snapshots` | `{points[], settings, job, vm_running, journal_pending, installed}` |
| `GET /api/snapshots/space` | disk size, free space, reserve, `can_create`, `can_clone`, blocked reasons, estimates |
| `POST /api/snapshots` | `{"action":"create","name","notes"}`, `restore` (`seq`, `skip_safety`), `delete` (`seq`), `rename` (`seq`,`name`,`notes`), `settings` (`max_auto`,`reserve_gb`,`auto_update`,`auto_repair`,`safety_before_restore`), `recover`; add `"shutdown_first":true` to stop the Mac. Long actions answer `202` and run as the single background job (`job` in `GET /api/snapshots` and `/api/vms`) |
| `GET /api/vms` | the Macs (active + clones) |
| `POST /api/vm/clone` | `{"label","from_seq","compress","shutdown_first"}` |
| `POST /api/vm/activate` | `{"dir","shutdown_first"}` |

## Tests

- `wsm_restore_points_tests`: naming, retention selection, space math, qemu-img output parsing, journal round trip
  and recovery planning, `vm.toml` rewriting.
- `wsm_restore_manager_tests`: runs `SnapshotManager` against a scratch root with tiny qcow2 disks (needs
  `qemu-img`; `WSM_TEST_QEMU_IMG` or the installed WSM's): create, restore of disk and firmware, safety point,
  busy refusal, space gate, retention, rename, delete, clone (new MAC/port/paths, from a point), VM switch, and
  recovery of an interrupted restore, create, clone and half-done switch. Never touches a real VM.
- `tools/ui-mock`: `flows-snapshots.mjs` (removed with the web Manager) and the `snapshots*` scenarios (now in `tools/mock-wsmd`);
  screenshots in `docs/media/snapshots`. The WinUI Snapshots section (Mac page): `pwsh scripts/smoke-winui.ps1 -Mock snapshots -Pages Snapshots`.

## Not verified

The HTTP layer in `wsmd` and the CLI were built but not exercised against a running daemon (the installed
daemon owns port 17421 and the only Mac). Nothing was run against the real `disk.qcow2`. First use on the real
Mac: shut it down, `wsm snapshot create --name "test"`, `wsm snapshot list`, then delete the test point.

## Export and import: backups outside the PC

A restore point lives inside `disk.qcow2`, so a dead disk takes it too. **Export** writes one restore point to a folder you choose
(a USB drive, a NAS share): `wsm snapshot export <id> <folder> [--no-compress]`, or **Export** on a restore point in Mac > Snapshots
(enter the folder under "Backups outside this PC"). **Import** makes a new Mac from such a folder: `wsm snapshot import <backup folder> [--name N]`
or the Import box. Code: `SnapshotManager::export_point` / `import_backup` (`restore_export.inc`), pure rules in `backup_export.hpp`,
tests in `wsm_backup_export_tests` and the export/import block of `wsm_restore_manager_tests` (scratch qcow2 images only).

* The result is the folder `wsm-backup-<seq>-<name>` containing `disk.qcow2` (stand-alone, `qemu-img convert -O qcow2 -c`, zstd, taken from that
  restore point's snapshot), `OVMF_VARS.fd`, `opencore.qcow2` and `manifest.json` (SHA-256 and size of each file, the point's name and notes).
  The manifest is written last, so a folder without one is an unfinished export and can't be imported.
* Needs the Mac shut down, like every restore point operation (the UI offers to shut it down). The destination must be a full path, outside
  WSM's own folder, and its drive needs the disk's allocated size plus 1 GB free (checked first; compression normally uses less).
* Resumable by file: if the export stops, run it again. `export-state.json` records finished stages; a finished disk, with its checksum, is reused
  (not recopied). A stopped `qemu-img convert` of the disk itself starts that one file again, because qemu-img cannot resume.
* Import verifies size, then SHA-256 of each copy, and `qemu-img check`, before anything is put in place. Copying resumes from a partial file
  (re-run the import); a checksum mismatch is retried once from the source, then refused and the partial is deleted. The new Mac gets its own
  name, MAC address and SSH port (like a clone), uses this PC's current Mac configuration (so a Mac must already be set up here), and is switched
  to with **Make active** / `wsm vm activate`. The current Mac is never touched. Needs the backup's size plus the "keep free" reserve.
* Not covered: encrypting the backup (use an encrypted drive), restoring on a PC that has no Mac set up yet, exporting the live Mac.
