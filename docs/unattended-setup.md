# Unattended first-boot provisioning (account, locale, ssh, agent)

Status:
- **Tested on Linux:**
  - builder, stager and first-boot script, run against a fake system tree with mocked macOS tools
    (`tests/guest/test-firstboot.sh`, 75 checks);
  - the builder's hash, kcpassword and FAT image (`tests/guest/test_provision_image.py`).
- **Not tested:**
  - **Never run on macOS.** The PowerShell builder has not been run either: no Windows here.

The approach follows Reims-Go ([Nwflower/Reims-Go](https://github.com/Nwflower/Reims-Go), see
[full-session.md](full-session.md#what-reims-go-does-that-wsm-does-not-and-the-other-way-round)): the
account is created **before the first login** from a provisioning volume. Setup Assistant never runs,
and only a password **hash** leaves Windows.

## Pieces

| File | Where it runs | What it does |
|------|---------------|--------------|
| `scripts/build-provision-image.py` | Windows host (Python) or CI | Builds the payload. `--stage-dir` writes a directory (QEMU virtual FAT, like today's WSMPAYLOAD); `--image` writes a FAT16 disk image labelled `WSMPROV` (via `scripts/wsm_fat.py`). |
| `scripts/build-provision-image.ps1` | Windows host, built-in tools only | The same payload, using .NET `Rfc2898DeriveBytes` (SHA-512) for the hash. `-Iso` writes an ISO 9660 + Joliet image through IMAPI2. |
| `src/wsm-guest/firstboot/wsm-stage-firstboot.sh` | macOS Recovery (Terminal) | Copies the payload to `<Data>/Library/WSM/firstboot/payload` (root, 0700), installs the LaunchDaemon and writes `.AppleSetupDone`. |
| `src/wsm-guest/firstboot/com.wsm.firstboot.plist` | `/Library/LaunchDaemons` | `RunAtLoad` once per boot, no KeepAlive. |
| `src/wsm-guest/firstboot/wsm-firstboot.sh` | First boot, root, before any login | Does the work below. Supports `--dry-run`, `--root <dir>` and `--no-cleanup`. |
| `src/wsm-guest/firstboot/wsm-provision.example.conf` | | Annotated manifest. |

### Payload

- `wsm-provision.conf`: the manifest. It holds `key=value` lines, CRLF is tolerated, and it is
  **parsed, never sourced**.
  - Every key has a whitelist pattern, enforced by both the builder and the first-boot script.
  - The script stops before changing anything if any of these appear: unknown values, control
    characters, `"`, a path in a file name, a reserved user name, a uid outside 501..599, or a time
    zone that is not in `/usr/share/zoneinfo`.
  - Unknown keys are logged and ignored.
- `shadowhash.plist`: `{"SALTED-SHA512-PBKDF2": {entropy: 128 bytes, iterations, salt: 32 bytes}}`.
  - This is exactly what macOS stores in `ShadowHashData`.
  - The builder uses 100 000 iterations by default and refuses fewer than 10 000.
- `authorized_keys`: WSM's ssh public key. CRLF is converted.
- `kcpassword`: **only with `--autologin`**. It is the same obfuscation as `provisioner.cpp`
  (`kcpassword("password")` = `0de82150a5d3af8ea3b91f7d`, test vector).
- `agent/`, optional:
  - `bin/*` -> `~/bin` (0755);
  - `LaunchAgents/com.wsm.*.plist` -> `~/Library/LaunchAgents` (only if the Label matches the file name);
  - `src/` -> `~/Library/Caches/WSM/src`, for the host to build later, because the Command Line Tools
    are not on a fresh system.
- The three scripts.

## What first boot does

Each step is recorded in `/Library/WSM/firstboot/steps/`. A reboot in the middle resumes at the first
unfinished step. After 3 failed boots the script gives up: it deletes the secrets and the daemon, and
keeps the log.

1. **Setup Assistant (system).**
   - Writes `.AppleSetupDone` (the stager already wrote it before the first boot) and
     `.AppleDiagnosticsSetupDone`, and removes the terms-of-service cookie.
   - Writes the global `com.apple.SetupAssistant` keys and the "no DEP record" markers.
   - Writes the managed `SkipSetupItems`.
   - The lists are **the same as `wsm-offline-setup.sh`**. `test_provision_image.py` fails if they
     drift apart.
2. **Account.**
   - Creates the account with `dscl .`: shell zsh, RealName, UniqueID, gid 20 and home; then
     `AuthenticationAuthority ;ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>`.
   - Stores the hash through the OpenDirectory API (JXA:
     `ODRecord setValue:forAttribute:"dsAttrTypeNative:ShadowHashData"`). The hash is passed in the
     environment, not on a command line.
   - Fallback when that fails: put the hash into the dslocal record with `plutil`, then
     `killall opendirectoryd` (launchd restarts it).
   - Adds the account to `admin` (if `user_admin=yes`) and runs `createhomedir`.
   - **An existing account with the same name but another uid is never touched**, and a uid taken by
     another account is refused.
   - `user_password_file` (plain text) is supported only as a discouraged fallback.
3. **Setup Assistant (user).** Writes the `DidSee*` and `LastSeen*` keys (from `sw_vers`), the
   per-user `SkipSetupItems`, `.skipbuddy` and the loginwindow version stamps. These are the same as
   `wsm-offline-setup.sh` / `wsm-fullsession-account.sh`.
4. **Language, region, keyboard, time zone, computer name.**
   - `AppleLanguages`/`AppleLocale` and `com.apple.HIToolbox` input sources, written both system-wide
     (the login window) and for the user. This is the same entry format as `wsm-fullsession-account.sh`;
     the names come from the host's table in `windows_region.cpp`.
   - The QEMU keyboard declared as ANSI.
   - `systemsetup -settimezone`.
   - `scutil --set ComputerName/LocalHostName/HostName`.
5. **Remote Login.**
   - Writes `~/.ssh/authorized_keys` (0600) and adds the user to `com.apple.access_ssh` if that group
     exists.
   - `launchctl enable system/com.openssh.sshd` and bootstrap. `systemsetup -setremotelogin` is not
     used: it needs Full Disk Access since macOS 13.
6. **Agent files** (see the payload above).
7. **Opt-ins**, off unless the manifest says `yes`:
   - `autologin`: `/etc/kcpassword` (0600) and `autoLoginUser`, then the login window is restarted
     once.
   - `sudo_nopasswd`: `/etc/sudoers.d/<user>`, checked with `visudo -cf` and installed 0440 root.
8. **Adaptive memory wish** (step `memory`): writes `/Library/Application Support/WSM/memory-setup.conf` with
   `adaptive = yes|no` (manifest `memory_adaptive`, default `yes`) and `limit_mib` (manifest `memory_limit_mib`,
   0 or 2048..4194304). Nothing is enabled here: the guest payload install reads the wish, puts WsmBus.kext into
   OpenCore if it is missing, and runs `wsmg memory setup` ([adaptive-memory.md](adaptive-memory.md#setup)).
   Builder: `build-provision-image.py --memory on|off --memory-limit-mib N`; `provision-guest.ps1 -Memory on|off
   -MemoryLimitMib N`.
9. **Finish.**
   - `chown` of the home; mode 0644 for the preference files the login window reads.
   - Writes the `done` marker, **deletes the payload** (hash, kcpassword), the LaunchDaemon and the
     script, then `launchctl bootout` of its own job.
   - The log `/Library/WSM/firstboot/firstboot.log` contains no password or hash (the test checks this).

## Host integration (Windows side)

1. Build the payload, for example `build-provision-image.py --stage-dir <tmp> …`. The options come
   from:
   - the password from `runtime\config\guest\password`;
   - the key `id_ed25519.pub`;
   - language, locale, keyboard and IANA time zone from `windows_region.cpp`;
   - `--autologin --sudo-nopasswd` for the **rootless runtime account**, which needs both today
     ([full-session.md](full-session.md)); neither for any other account.

   A C++ port is small: BCrypt `BCryptDeriveKeyPBKDF2` with `BCRYPT_SHA512_ALG`, 128-byte output,
   then the XML plist text as in the `.ps1`.
2. Attach the payload read-only. Either:
   - a virtual FAT drive of the stage directory, as `make_payload` does today: `-drive file=fat:<dir>`,
     label `WSMPROV`; or
   - the FAT image or ISO as a USB disk or CD.
3. In Recovery, where WSM already types into Terminal (`provisioner.cpp`), type:

   ```bash
   sh /Volumes/WSMPROV/wsm-stage-firstboot.sh
   ```

   The script exits 0 on success; it exits 1 with "no Data volume" or "… missing". Then shut down,
   detach the volume and delete the stage directory on Windows.
4. Boot. Wait for ssh, which `desktop_probe_command` already does. Then read
   `/Library/WSM/firstboot/done` (`ok` or `failed`) and the log over ssh.

**Relation to `wsm-offline-setup.sh`.** That script does everything in Recovery, including the
account (`dscl -f … -passwd` with the plain password) and the runtime profile.
- **Smallest change:** keep it for the runtime profile, and replace its account step with staging
  first boot. The account is then hash-based and created by the live system's own tools.
- **Both paths can coexist:** first boot sees an existing account with the right uid and only
  completes the missing pieces.

## Compared with Reims-Go

| | Reims-Go | WSM first boot |
|---|---|---|
| Account before the first login | Yes (guest agent + OpenDirectory, from `REIMSPROV`) | Yes (LaunchDaemon + OpenDirectory/dscl, from `WSMPROV`) |
| Password leaves the host as | Salted PBKDF2-SHA512 hash | Same (plain text only as an explicit fallback key) |
| Autologin, password-less sudo | Never | Opt-in per manifest. The rootless runtime needs them; a full-session account does not |
| Setup Assistant | Skipped | Skipped, with the same keys as WSM's existing scripts |
| Region, keyboard, time zone | At first boot | At first boot (system and user) |
| Remote Login | n/a | Enabled with WSM's key |
| Agent install | Its own agent | WSM files from the payload; built later by the host |
| How the job gets onto the disk | Its own agent in the image | Recovery stager (WSM already drives Recovery) |
| Resumable, self-removing | n/a | Per-step markers; payload, daemon and script removed |

## Still manual, or not covered

- **Apple ID / iCloud sign-in is never automated** and never will be: there is no supported way, and
  credentials must not pass through WSM. Users sign in themselves in System Settings if they want.
- **TCC grants** (Screen Recording, Accessibility, Full Disk Access): a separate flow, see
  [unattended-grants.md](unattended-grants.md). It needs the helpers built, so it comes after first boot.
- **Default browser (WSM Link Router)**: also needs a build first. `install-link-router.sh --install --plist`
  avoids the dialog ([link-router.md](link-router.md)).
- **Command Line Tools** (to build the helpers): installed by the host's existing flow.
- **SecureToken / FileVault:** an account created this way has no SecureToken until it logs in with a
  password once. WSM guests do not use FileVault, so nothing depends on it.
- **macOS installation itself** (the installer, the Recovery round trip) stays as it is.

## First-run test plan (in a WSM guest, never on a real Mac)

1. Build:
   - `python scripts/build-provision-image.py --stage-dir C:\…\prov --password-file … --authorized-keys …`;
   - also the `.ps1` with `-Iso`, then compare the two `wsm-provision.conf` files (only the comment
     line differs).
2. Dry run on an installed guest, over ssh with the payload copied to `/tmp/prov`:
   - `sudo sh /tmp/prov/wsm-firstboot.sh --payload /tmp/prov --dry-run` lists the steps and changes
     nothing;
   - with a new `user_name`, uid 502 and `--no-cleanup`, a real run creates a second account.
     `dscl . -authonly <user> <password>` succeeds, which proves the hash. Delete the account
     afterwards with `sysadminctl -deleteUser`.
3. On a fresh install:
   - Recovery: run `wsm-stage-firstboot.sh`, then reboot;
   - first boot: the login window (or the desktop with autologin) appears **with no Setup Assistant**;
   - check ssh with the key, `done` = `ok`, the payload and daemon gone, and the log.
4. Keyboard and locale: type the `y`/`z` keys with a Swiss German manifest; check the menu bar clock's
   time zone.
5. Failure path: set `user_uid` to one that is in use. First boot logs the refusal and retries on the
   next two boots, then gives up and deletes the payload.
