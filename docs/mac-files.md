# Mac files in Windows Explorer (`wsmfs`)

`wsmfs.exe` shows the macOS guest's home folder (`/Users/wsm`) as a normal Explorer folder, **WSM Mac**
(`%USERPROFILE%\WSM-Mac`, with a navigation-pane entry). Files appear instantly as cloud-style placeholders,
download on first open, and edits made on Windows are uploaded back.

* **No driver, no administrator rights, no package identity.** It is an ordinary user-mode process.
* Transport: SFTP v3 spoken over `ssh.exe -s ... sftp` to `127.0.0.1:<ssh_port>` with WSM's own guest key
  (the same options `window_streamer` uses, plus `-F NUL`). Nothing else is reachable.
* Presentation: the Windows **Cloud Files API** (`cfapi.h`, the OneDrive mechanism), registered through
  `StorageProviderSyncRootManager` (falls back to `CfRegisterSyncRoot`).

Why not the alternatives (all tried on this machine): WinFsp/SSHFS-Win needs an admin driver install; WebDAV via
WebClient caps files at 50 MB and needs admin to change; SMB needs a macOS SMB password hash (changing the Mac
password risks the keychain) and Windows 11 refuses guest logons; ProjFS is not installed (`ProjectedFSLib.dll`
and the `prjflt` service are absent; enabling it needs admin).

## Running it

```
wsmfs mount [--root DIR] [--wsm-dir DIR] [--guest-root /Users/wsm] [--port N] [--key FILE]
            [--poll MS] [--window N] [--verbose]
wsmfs unmount              # asks the running provider to stop (also Ctrl+C in the mount console)
wsmfs status               # running? + counters (online, populated folders, pending uploads, conflicts)
wsmfs unregister           # after unmount: remove the "WSM Mac" navigation entry
wsmfs ls|stat|bench PATH   # SFTP diagnostics against the guest (bench reads a file and prints MB/s; --bytes N)
```

Defaults: `--wsm-dir` = `%LOCALAPPDATA%\Programs\WSM` (or `WSM_DIR`); the key is
`<wsm-dir>\runtime\config\guest\id_ed25519` and the port is read from `vm.toml` (both read-only; the WSM folder is
never modified). Log: `%LOCALAPPDATA%\WSM-Files\wsmfs.log`; status: `...\status.json`.
`wsmfs.exe` needs `wsm.ico` beside it (copied by the build) for the Explorer icon.

`unmount` deliberately **leaves the sync root registered**: unregistering turns placeholders into plain files and a
later mount would try to upload them. While the provider is not running, already-downloaded files stay readable and
cloud-only ones fail with "The cloud file provider is not running". Starting it again resumes everything.

Build: part of the normal CMake project (`target wsmfs`, library `wsmfs-core`); tests `wsmfs_sftp_tests`,
`wsmfs_name_tests`. Live test: `scripts/test-mac-files-live.ps1`.

## Behaviour

| Action | What happens |
|---|---|
| Open a folder | `FETCH_PLACEHOLDERS`: one SFTP listing, sizes/mtimes/dir flags set, folder marked fully populated (1,000 entries: ~60-300 ms) |
| Open a file | `FETCH_DATA`: pipelined 64 KiB SFTP reads (48 in flight) feed 1 MiB `TRANSFER_DATA` blocks on a second thread; progress is reported; up to 64 MiB per callback, progressive hydration |
| Edit on Windows | watcher sees the change, waits 1.5 s, uploads to a temp file (`.wsmfs-<hex>.tmp`), restores mode/mtime, then atomically renames over the original (`posix-rename`), and marks the file in sync |
| Create / mkdir | uploaded the same way, then converted to a placeholder |
| Rename / delete | `NOTIFY_RENAME` / `NOTIFY_DELETE` perform the remote rename/unlink *before* Windows commits it; failure (e.g. Mac offline) fails the operation instead of diverging |
| Change on the Mac | polled (below); new/removed/changed entries are reflected in already-visited folders |

Remote change polling (guest stays idle otherwise): nothing is polled until a folder has been listed. Every `--poll` (5 s) the provider `lstat`s each populated folder (up to 64, least recently checked first, 3 s budget per tick); a changed
directory mtime/size triggers a re-list. A hot folder (active in the last 2 min) is also re-listed every 30 s,
because editing a file's contents does not change its folder's mtime; cold ones every 5 min. A folder whose change was just seen is re-listed once more on the next tick (1 s mtime resolution). So Mac-side
adds/removes/renames appear in ~5-10 s, Mac-side content edits in up to ~30 s. `Provider::remote_dir_changed()` is
the hook for a future guest-side fsevents helper to push changes instead.

### Conflict policy (never silently overwrite)
A local edit carries the remote `(size, mtime)` it was based on (stored in the placeholder identity). Before
replacing the remote file the provider re-checks it. If the Mac copy changed in the meantime (or a brand-new local
file collides with an existing remote name and nothing is known about the remote), the local version is uploaded
as `name (conflict WSM-Windows YYYYMMDD-HHMMSS).ext`, the local file is renamed to match, and the Mac's version
reappears under the original name. Both are kept. A local file is never written over a Mac symlink or directory.
Change detection is size + mtime (no hashing): a same-size edit that also keeps the identical mtime second would be
missed.

### Name mapping (`name_map.hpp`, tested)
* Names are shown as **NFC**; names go back to the Mac as the NFC string Windows gave us (APFS is
  normalization-insensitive; lookups match NFD originals).
* `< > : " | ? * \`, control characters, a trailing dot/space, the first letter of a reserved device name
  (`CON`, `PRN`, `AUX`, `NUL`, `COM1-9`, `LPT1-9`, `CONIN$`, `CONOUT$`, with or without extension) and the escape
  character itself are written as `％` (U+FF05) + two hex digits (`a:b` -> `a％3Ab`; a literal `％` is `％％`).
  Decoding is exact. (Finder displays a POSIX `:` as `/`; either way the on-disk name is escaped.)
  Windows-side names containing `％XX` therefore create the corresponding Mac name.
* Skipped, and logged once per entry: names that are not valid UTF-8, entries whose Windows path would exceed 240
  characters, names that collide case-insensitively with an earlier entry (case-sensitive APFS volumes), sockets/
  FIFOs/devices, symlinks that are not regular files inside the guest root.
* Hidden: `.DS_Store`, `._*`, `.Spotlight-V100`, `.fseventsd`, `.Trashes`, `.TemporaryItems`,
  `.DocumentRevisions-V100`, `.VolumeIcon.icns`, `.localized`, `.apdisk`, `.com.apple.timemachine.donotpresent`, and
  our own `.wsmfs-*.tmp`. Windows `desktop.ini`/`Thumbs.db` are never uploaded.
* Symlinks: shown (read-only) only if they point at a regular file inside the guest root. Directory symlinks
  (e.g. WSM's own `Windows Desktop`) are not exposed. Nothing is ever written through a symlink.
* Permissions are not mapped to ACLs. Existing files keep their mode when overwritten; new files get 0644, new
  folders 0755. The executable bit cannot be set from Windows.

## Security notes
* Only `127.0.0.1` and the port from WSM's config are accepted (`spawn_ssh_sftp` refuses anything else); only WSM's
  guest key; `ssh -F NUL` ignores user config (`ProxyCommand`, `ControlMaster`, ...). No `sudo`, no escalation.
* Every remote path is built from validated single components (no `/`, no NUL, no `.`/`..`; `％2F` typed on Windows is
  rejected). Resolution walks each component with `lstat` and **refuses to traverse symlinks**, so a path cannot leave
  the guest root. Names received from the guest are filtered the same way before any Windows path is created.
  Residual risk: a symlink *as the final component* is followed on `open` for reads after a realpath check (TOCTOU
  window).
* Resource caps: packets <= 1 MiB, names <= 4 KiB, <= 200,000 entries per folder, 16 MiB read queue, 48 requests/
  transfer window, startup scan <= 200,000 items, 64 polled folders. File contents are never logged (paths are).
* The ssh child is in a kill-on-close job object; `ssh` stderr is kept (2 KiB) for diagnostics only.

## Offline behaviour
The SFTP session reconnects lazily with back-off (0.5 s doubling to 8 s), so callers never queue behind a dead guest:
a refused port fails in tens of milliseconds ("no connection" -> `STATUS_CLOUD_FILE_NETWORK_UNAVAILABLE`); a port that
accepts but never answers is cut after 5 s (request timeout). A killed/dropped ssh is reconnected transparently on the
next call (verified). Deletes/renames that cannot reach the Mac are refused, uploads are retried every 10 s (60
attempts) and re-discovered by the startup scan after a restart.

## Limits and known gaps
* **Throughput is bounded by the VM's SSH path**, not the client: on the test machine `ssh wsm 'cat file'` ran at
  ~22-55 MB/s depending on load, and `wsmfs bench` reached 29-43 MB/s (window 48). A 100 MB/s target was not reachable
  there. `--window` tunes pipelining (4: 28 MB/s, 16: 39, 48: 43, 128: 37 on one run).
* Cloud-only files are hydrated on open: opening a 1 GiB file with an app that reads it entirely takes as long as
  the transfer. Progressive hydration lets apps read the front first.
* Deleting a folder works (Windows enumerates and deletes children first, each propagating; verified, including a
  never-opened folder). A non-empty Mac folder is never removed recursively by the provider itself (`directory not
  empty` unless it only holds Mac metadata). Moving a file *out* of the sync root is refused (copy instead), except to
  the Recycle Bin, which deletes the Mac copy.
* Only `/Users/wsm`; `/Applications` and `/Volumes` are future work (`--guest-root` selects another root).
* No fsevents push yet; no per-file sync-status UI beyond Explorer's own icons; no Windows-side status text.
* SFTP v3 has second-resolution timestamps and no hard links; the `posix-rename@openssh.com` extension is used when
  advertised (otherwise overwrite = remove + rename, which is not atomic).
* Single mount per user (named mutex); the sync-root id is `WSM!<SID>!Mac`.
