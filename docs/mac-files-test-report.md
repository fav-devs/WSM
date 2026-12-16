# wsmfs test report

Machine: Windows 11 Pro 26200, non-elevated user, unpackaged exe. Guest: the live WSM macOS VM, `ssh wsm`
(127.0.0.1:2222). Guest writes were confined to `/Users/wsm/wsm-files-test`. Build: MSVC 2022 BuildTools, Release.

## 1. Registration without admin (verified first)
* `CfRegisterSyncRoot` / `CfConnectSyncRoot` / `CfCreatePlaceholders` / `CfUnregisterSyncRoot` from a plain exe: all `S_OK`.
* WinRT `StorageProviderSyncRootManager::Register` (no package identity): OK. A system broker then wrote
  `HKLM\...\Explorer\SyncRootManager\<id>` (NamespaceCLSID, DisplayNameResource, IconResource, `UserSyncRoots\<SID>`)
  and `HKCU\Software\Classes\CLSID\{...}` with `System.IsPinnedToNamespaceTree=1`.
* Explorer UI Automation tree shows a navigation-pane item **"WSM Mac"** while the provider is registered. The icon
  was not confirmed visually (windows overlapped in my screenshots).
* ProjFS: not installed (no `ProjectedFSLib.dll`, no `prjflt` service); not needed.

## 2. Unit tests (CTest)
* `wsmfs_sftp_tests` - PASS: attrs codec incl. truncation at every byte; init/version/extensions; stat/lstat/
  realpath/mkdir/rename (with and without `posix-rename`)/remove/rmdir; readdir paging (1,000 entries, 7 per page);
  hostile names filtered; pipelined `read_range` (3 MiB, unaligned sub-range, cancel leaves connection usable,
  short reads, EOF); out-of-order responses routed by id; pipelined `write_all`; request timeout kills the stream
  fast and later calls fail immediately; peer hang-up fails pending calls; 2 GiB packet length rejected; `Session`
  reconnect, fail-fast and back-off (<=1 connect attempt for 20 calls), shutdown.
* `wsmfs_name_tests` - PASS: NFD->NFC (accent, Hangul), forbidden characters, controls, trailing dot/space, reserved
  names (case, extension, COM0/COM10 not reserved), escape character doubling, malformed escapes, NFC/NFD and
  case collisions, hidden Mac metadata (incl. `.wsmfs-*.tmp`), invalid UTF-8/NUL/empty names, long names/paths,
  escape-lengthening, no traversal output.
* Existing 7 tests: 5 pass. `wsm_core_tests` (exit 0xc0000409 in the Mach-O step) and `wsm_runtime_storage_tests`
  ("needs about 59.7 GB of free space") **fail identically on the untouched baseline commit 92e4b99**, i.e. they are
  environmental on this machine, not caused by this branch. The full-solution build also fails only for
  `WsmManager` (missing `WebView2.h`, third_party not present) - baseline behaviour.

## 3. Live tests (`scripts/test-mac-files-live.ps1`, final run: 0 failures)
| Test | Result |
|---|---|
| Browse home | root listed (17 entries, ~0.2-0.6 s first time incl. ssh start) |
| List 1,000-entry folder | 56-70 ms warm; 311 ms from Explorer cold path (<1 s target met) |
| 10 MB hydrate + SHA-256 | matches Mac, 0.12-0.4 s |
| 1 GB hydrate + SHA-256 | matches Mac (separate manual run). 41-62 s = 17-25 MB/s while the guest path was at ~22-55 MB/s raw (`ssh cat`) |
| Edit on Windows | reaches Mac in ~2-6 s; second edit works; mode/mtime kept |
| Create dir/file, Unicode name | uploaded; `café` NFC name and `?`/`*` in contents fine |
| Rename (Win), delete (Win), folder delete incl. never-opened folder | propagate; renamed file not re-uploaded when size+mtime unchanged |
| Mac create / rename / delete | appear on Windows in ~5-10 s |
| Mac edit of an already-downloaded file | placeholder refreshed within ~30 s, new content read |
| Both sides edit same file | Mac copy kept; Windows version saved as `name (conflict WSM-Windows ...)` |
| ssh killed mid-session | next operation reconnects transparently (list 30 ms) |
| Idle CPU | 0.000 CPU-s over 15 s; ~27 MB working set |
| Port closed (`--port 2299`, i.e. "VM off") | hydrated file readable; cloud-only read and folder list fail in ~40 ms with "no connection" |

Bugs found and fixed during testing: oplock handles invalidated by indexers (E_HANDLE) -> plain handles; unmount
unregistering the sync root turned placeholders into files and re-uploaded them (and leaked `.wsmfs-*.tmp`) -> keep
the registration, hide temp names; false conflict after a failed in-sync mark -> remember last upload as base;
`CF_UPDATE_FLAG_DEHYDRATE` race with an in-flight upload -> skip busy files; stale folders restored after restart ->
startup scan registers already-populated folders.

## 4. VM-off test you can run (without stopping the VM here)
1. Fast, no VM change: `wsmfs unmount`, then `wsmfs mount --port 2299` (nothing listens there). Expect: downloaded
   files open; cloud-only files and unopened folders fail immediately with "cloud file provider ... network
   unavailable"; edits/deletes of synced files are refused or retried; `wsmfs mount` on the real port recovers.
2. Real power-off: stop the VM from WSM; within ~5-10 s Explorer operations that need the Mac must fail (not hang >5 s
   when the forward still accepts connections); start the VM and the next operation succeeds without restarting
   `wsmfs`. (Timeout path is unit-tested; the "forward open but guest dead" case was not run live.)

## 5. Not tested / quirks not verified
* Icon rendering of "WSM Mac"; status/overlay icons; Explorer's progress dialog during hydration.
* Real VM power-off; sleep/resume; Windows restart with the provider not auto-started (nothing starts it yet; wsmd
  hook not wired).
* Office/other safe-save flows (rename-over patterns), antivirus interplay, files > 4 GiB, > 200k-entry folders,
  paths near the 240-character limit, case-sensitive APFS volumes, non-UTF-8 names, symlink variants.
* `CF_UPDATE_FLAG_DEHYDRATE` on large hydrated files in use by another process; moving items out/in via Explorer;
  `/Applications` and `/Volumes`.
* Throughput >100 MB/s: not achievable here (raw SSH to the guest is the limit).
