# whp_memprobe

Answers the question adaptive memory ([docs/adaptive-memory.md](../../docs/adaptive-memory.md)) cannot answer
without a Windows PC: **can Windows take memory back from behind a running WHPX guest, and does the guest keep working?**
It answers it for both ways QEMU can hold guest RAM:

- **private** (`memory-backend-ram,share=off`): VirtualAlloc'd memory. Version 1 of the probe tested only this.
- **section** (`share=on`, WSM's real layout): a pagefile-backed section that QEMU maps (the view WHPX maps into the
  guest) and reims-vgpu's library maps again (views of guest buffers). The probe makes the same two views.

It creates its own tiny Hyper-V guest (no QEMU, no macOS), touches all of its RAM, gives one slice back with each
method, and checks each one:

- how much left the working set; the change in the PC's available RAM, commit charge and (as administrator) its
  standby / modified / free page lists, after a settle time;
- whether the guest still runs (a watchdog cancels a guest that does not come back: **HANG**, the failure seen with
  `balloon=discard` on the real VM), what it reads afterwards (zeroes or the old data) and how long the re-touch took;
- coherence both ways through both views: the guest writes and QEMU's view and the library's view must read it; each
  view writes and the guest must read it. A stale hypervisor mapping, or a view left on a page the section dropped,
  shows here.

| method | what it calls |
|---|---|
| discard | `DiscardVirtualMemory` |
| reset | `VirtualAlloc(MEM_RESET)` + `VirtualUnlock` |
| offer | `OfferVirtualMemory` / `ReclaimVirtualMemory` |
| decommit | `VirtualFree(MEM_DECOMMIT)` (NtFreeVirtualMemory) / `VirtualAlloc(MEM_COMMIT)` |
| trim | `VirtualUnlock` alone (pages leave the working set; the section keeps their contents) |
| trim-reset | `MEM_RESET` on the view, then `VirtualUnlock` |
| trim-held | trim while the library's view has the pages mapped and touched (a live GPU buffer) |
| unmap | `WHvUnmapGpaRange` + `UnmapViewOfFile2` back to a placeholder, then `MapViewOfFile3` + `WHvMapGpaRange` |
| empty-ws | `EmptyWorkingSet` on the process |
| setws | `SetProcessWorkingSetSizeEx(-1, -1)` |

Nothing is installed or changed on the PC. No admin rights needed; "Windows Hypervisor Platform" must be on (it is,
wherever WSM runs). Do not run it while the Mac VM runs if the PC is short of memory: it takes the RAM you give it.

## Build and run

With Visual Studio or its Build Tools (C++ workload), in PowerShell from the repository:

```powershell
powershell -ExecutionPolicy Bypass -File tools\whp-memprobe\build-and-run.ps1 -MiB 2048
```

That copies the source to `%TEMP%\memprobe`, builds `whp_memprobe.exe` there with `vcvars64.bat` + `cl`, runs it and
saves the output to `%TEMP%\memprobe\result.txt`. By hand, in an "x64 Native Tools" prompt:

```bat
cl /nologo /O2 /W3 whp_memprobe.c psapi.lib advapi32.lib
whp_memprobe.exe 2048 --settle 1500
```

Or with MinGW: `x86_64-w64-mingw32-gcc -O2 -Wall -o whp_memprobe.exe whp_memprobe.c -lpsapi -ladvapi32`
(`tests/memory/run.sh` builds it this way on Linux, to keep it compiling).

Options: `[64..8192 MiB, default 1024]`, `--section` or `--private` (default: both), `--settle MS` (default 1500),
`--touch-decommitted` (private: what the guest gets from decommitted memory). Send back the last line, the one that
starts with `RESULT`.

## What the result decides

The last lines name the `balloon=` mode for WSM (section RAM): `trim-reset` when both trim methods pass, `trim` when
only it passes, `off` when neither does. Verdicts per method: **PASS** (the pages left the working set, the guest ran
and every coherence check held), **kept** (safe but nothing left the working set), **refused** (Windows refused the
call), **BROKEN** (wrong data or a guest exit QEMU would not expect), **HANG**.

| Result on section RAM | Mode |
|---|---|
| trim and trim-reset PASS | `wsm memory release trim-reset` (no pagefile write for released pages) |
| trim PASS | `wsm memory release trim` |
| neither | `off`: the balloon still shrinks macOS, Windows keeps the pages |

The private-RAM rows (discard, reset, decommit) are kept for comparison: QEMU uses them only with `share=off`, which
reims-vgpu cannot run on. Expected on section RAM: decommit refused (a view cannot be decommitted), discard either
refused or BROKEN/HANG (the hang seen on the real VM), trim PASS with `commit-` 0 (the section keeps its charge) and the
old data read back.
