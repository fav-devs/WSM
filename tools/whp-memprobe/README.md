# whp_memprobe

Answers the one question adaptive memory ([docs/adaptive-memory.md](../../docs/adaptive-memory.md)) cannot answer
without a Windows PC: **can Windows take memory back from behind a running WHPX guest, and does the guest keep working?**

It creates its own tiny Hyper-V guest (no QEMU, no macOS), touches all of its RAM, gives slices back in four ways
(DiscardVirtualMemory, MEM_RESET + VirtualUnlock, OfferVirtualMemory, MEM_DECOMMIT) and checks each one:

- how much left the working set (and the commit charge);
- whether the guest still runs and what it reads afterwards (zeroes or the old data);
- coherence both ways: a value the guest writes must be seen by the host, and the other way round. A stale hypervisor
  mapping would show here.

Nothing is installed or changed on the PC. No admin rights needed; "Windows Hypervisor Platform" must be on (it is,
wherever WSM runs).

```bash
x86_64-w64-mingw32-gcc -O2 -Wall -o whp_memprobe.exe tools/whp-memprobe/whp_memprobe.c -lpsapi
```

Run `whp_memprobe.exe` (512 MiB of guest RAM by default; `whp_memprobe.exe 1024` for more,
`--touch-decommitted` to also see what the guest gets from decommitted memory). Send back the last line, the one
that starts with `RESULT`.

What the result decides (the `balloon=` mode of `wsm-bus-pci`):

| Result | Mode |
|---|---|
| discard: resident drops, guest ok, both coherence checks ok | `discard` (the default) |
| only reset+unlock works | `reset` |
| decommit/commit works too | `decommit` is possible: it also returns the commit charge |
| none works | adaptive memory stays a report only (`off`); the balloon still shrinks macOS but Windows keeps the pages |
