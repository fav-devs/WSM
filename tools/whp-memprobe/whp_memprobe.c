/*
 * whp_memprobe - can Windows take memory back from behind a RUNNING Hyper-V (WHPX) guest? (docs/adaptive-memory.md)
 *
 * Adaptive memory needs QEMU (accel=whpx) to drop the Windows memory behind guest pages that the Mac's balloon gave up,
 * while the VM keeps running. This program finds out on the PC it runs on, with a tiny guest of its own (no QEMU, no
 * macOS, nothing installed, nothing changed on the system), for both ways QEMU can hold guest RAM:
 *
 *   private  VirtualAlloc, QEMU's memory-backend-ram,share=off (qemu_anon_ram_alloc).
 *   section  WSM's real layout: memory-backend-ram,share=on, which reims-vgpu's QEMU makes a pagefile-backed section
 *            (CreateFileMapping, SEC_COMMIT) mapped by QEMU (the view WHPX maps into the guest) AND by reims-vgpu's
 *            library (MapViewOfFile3 views of guest buffers). Here: view 1 = QEMU's, mapped into the partition; view 2
 *            = the library's, a second mapping of the same section.
 *
 *   1. a WHP partition, one vCPU, a 30-byte 32-bit guest program that writes or sums the first dword of every page;
 *   2. for each way of giving memory back, on its own slice of guest RAM:
 *        - the guest writes the slice (it is resident, with known contents); counts and the PC's memory are sampled;
 *        - give the slice back; after a settle time (Windows' modified-page writer and compression run on their own)
 *          count what left the working set, the process's and the PC's commit, the PC's available RAM and (as
 *          administrator) the standby / modified / free page lists;
 *        - take it back where the method needs it; the guest reads the slice, under a watchdog: a guest that does not
 *          come back within its time is a HANG (the vCPU is cancelled) - the failure seen with balloon=discard;
 *        - what it read (zeroes, the old data, mixed) and how long the re-touch took;
 *        - COHERENCE, both ways and through both views: the guest writes, view 1 and view 2 must read it; view 2 writes,
 *          the guest must read it; view 1 writes, the guest must read it. A stale hypervisor mapping, or a view left
 *          pointing at a page the section no longer uses, shows here as a mismatch.
 *   3. one line, RESULT {...}, with every number, and the balloon= mode it recommends for wsm-bus-pci.
 *
 * Methods: discard (DiscardVirtualMemory), reset (MEM_RESET + VirtualUnlock), offer (OfferVirtualMemory /
 * ReclaimVirtualMemory), decommit (VirtualFree MEM_DECOMMIT = NtFreeVirtualMemory; MEM_COMMIT back), trim (VirtualUnlock
 * alone), trim-reset (MEM_RESET then VirtualUnlock), trim-held (trim while view 2 has the pages mapped and touched, as a
 * live library buffer would), unmap (WHvUnmapGpaRange + UnmapViewOfFile2 back to a placeholder, then MapViewOfFile3 +
 * WHvMapGpaRange again), empty-ws (EmptyWorkingSet on the process), setws (SetProcessWorkingSetSizeEx(-1, -1)).
 *
 * Build (Visual Studio, "x64 Native Tools" prompt or after vcvars64.bat):
 *     cl /nologo /O2 /W3 whp_memprobe.c psapi.lib advapi32.lib
 * or MSYS2 / mingw:  x86_64-w64-mingw32-gcc -O2 -Wall -o whp_memprobe.exe whp_memprobe.c -lpsapi -ladvapi32
 * Run (Windows with "Windows Hypervisor Platform" on, no admin needed; as administrator it also reads the page lists):
 *     whp_memprobe.exe [MiB of guest RAM, 64..8192, default 1024] [--section | --private] [--settle MS] [--touch-decommitted]
 * Output: a table per backing, then one line starting with RESULT (JSON) to paste back.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <stdarg.h>
#include <winhvplatform.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096u
#define CODE_GPA 0x0u
#define DATA_GPA 0x100000u   /* 1 MiB */
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

/* ---- WinHvPlatform.dll and the newer kernel32 calls, loaded at run time (the program says what is missing) ---- */
typedef HRESULT (WINAPI *pGetCapability)(WHV_CAPABILITY_CODE, VOID *, UINT32, UINT32 *);
typedef HRESULT (WINAPI *pCreatePartition)(WHV_PARTITION_HANDLE *);
typedef HRESULT (WINAPI *pSetupPartition)(WHV_PARTITION_HANDLE);
typedef HRESULT (WINAPI *pDeletePartition)(WHV_PARTITION_HANDLE);
typedef HRESULT (WINAPI *pSetPartitionProperty)(WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY_CODE, const VOID *, UINT32);
typedef HRESULT (WINAPI *pMapGpaRange)(WHV_PARTITION_HANDLE, VOID *, WHV_GUEST_PHYSICAL_ADDRESS, UINT64, WHV_MAP_GPA_RANGE_FLAGS);
typedef HRESULT (WINAPI *pUnmapGpaRange)(WHV_PARTITION_HANDLE, WHV_GUEST_PHYSICAL_ADDRESS, UINT64);
typedef HRESULT (WINAPI *pCreateVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
typedef HRESULT (WINAPI *pRunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32);
typedef HRESULT (WINAPI *pCancelRunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
typedef HRESULT (WINAPI *pSetVpRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32, const WHV_REGISTER_VALUE *);
typedef HRESULT (WINAPI *pGetVpRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32, WHV_REGISTER_VALUE *);
typedef ULONG (WINAPI *pDiscardVirtualMemory)(PVOID, SIZE_T);
typedef DWORD (WINAPI *pOfferVirtualMemory)(PVOID, SIZE_T, DWORD);
typedef DWORD (WINAPI *pReclaimVirtualMemory)(PVOID, SIZE_T);
typedef PVOID (WINAPI *pVirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID (WINAPI *pMapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL (WINAPI *pUnmapViewOfFile2)(HANDLE, PVOID, ULONG);
typedef LONG (WINAPI *pNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);

static struct {
    pGetCapability GetCapability;
    pCreatePartition CreatePartition;
    pSetupPartition SetupPartition;
    pDeletePartition DeletePartition;
    pSetPartitionProperty SetPartitionProperty;
    pMapGpaRange MapGpaRange;
    pUnmapGpaRange UnmapGpaRange;
    pCreateVirtualProcessor CreateVirtualProcessor;
    pRunVirtualProcessor RunVirtualProcessor;
    pCancelRunVirtualProcessor CancelRunVirtualProcessor;
    pSetVpRegisters SetVpRegisters;
    pGetVpRegisters GetVpRegisters;
} whv;
static pDiscardVirtualMemory Discard;
static pOfferVirtualMemory Offer;
static pReclaimVirtualMemory Reclaim;
static pVirtualAlloc2 VAlloc2;
static pMapViewOfFile3 MapView3;
static pUnmapViewOfFile2 UnmapView2;
static pNtQuerySystemInformation NtQSI;

static char result_json[32768];
static size_t rj;

static void jappend(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(result_json + rj, sizeof(result_json) - rj, fmt, ap);
    va_end(ap);
    if (n > 0 && rj + (size_t)n < sizeof(result_json)) rj += (size_t)n;
}

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* 32-bit, no paging: EDX = 0 write EAX to the first dword of ECX pages from EDI; EDX = 1 sum them into EBX. Then OUT. */
static const uint8_t guest_code[] = {
    0x85, 0xD2,                         /* test edx, edx        */
    0x75, 0x0D,                         /* jnz read             */
    0x89, 0x07,                         /* w: mov [edi], eax    */
    0x81, 0xC7, 0x00, 0x10, 0x00, 0x00, /* add edi, 4096        */
    0x49,                               /* dec ecx              */
    0x75, 0xF5,                         /* jnz w                */
    0xEB, 0x0D,                         /* jmp done             */
    0x31, 0xDB,                         /* read: xor ebx, ebx   */
    0x03, 0x1F,                         /* r: add ebx, [edi]    */
    0x81, 0xC7, 0x00, 0x10, 0x00, 0x00, /* add edi, 4096        */
    0x49,                               /* dec ecx              */
    0x75, 0xF5,                         /* jnz r                */
    0xE6, 0xE9,                         /* done: out 0xE9, al   */
    0xF4,                               /* hlt                  */
};

static int load_apis(void)
{
    HMODULE m = LoadLibraryA("WinHvPlatform.dll");
    if (!m) return 0;
#define L(name) if (!(whv.name = (p##name)(void *)GetProcAddress(m, "WHv" #name))) return 0
    L(GetCapability); L(CreatePartition); L(SetupPartition); L(DeletePartition); L(SetPartitionProperty);
    L(MapGpaRange); L(UnmapGpaRange); L(CreateVirtualProcessor); L(RunVirtualProcessor); L(CancelRunVirtualProcessor);
#undef L
    whv.SetVpRegisters = (pSetVpRegisters)(void *)GetProcAddress(m, "WHvSetVirtualProcessorRegisters");
    whv.GetVpRegisters = (pGetVpRegisters)(void *)GetProcAddress(m, "WHvGetVirtualProcessorRegisters");
    HMODULE k = GetModuleHandleA("kernel32.dll"), kb = GetModuleHandleA("kernelbase.dll");
    Discard = (pDiscardVirtualMemory)(void *)GetProcAddress(k, "DiscardVirtualMemory");
    Offer = (pOfferVirtualMemory)(void *)GetProcAddress(k, "OfferVirtualMemory");
    Reclaim = (pReclaimVirtualMemory)(void *)GetProcAddress(k, "ReclaimVirtualMemory");
    if (kb) {   /* Windows 10 1803+: placeholders, for the unmap method (the library uses the same calls) */
        VAlloc2 = (pVirtualAlloc2)(void *)GetProcAddress(kb, "VirtualAlloc2");
        MapView3 = (pMapViewOfFile3)(void *)GetProcAddress(kb, "MapViewOfFile3");
        UnmapView2 = (pUnmapViewOfFile2)(void *)GetProcAddress(kb, "UnmapViewOfFile2");
    }
    NtQSI = (pNtQuerySystemInformation)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
    return whv.SetVpRegisters && whv.GetVpRegisters;
}

/* ---- the PC's memory ---- */
typedef struct {   /* SYSTEM_MEMORY_LIST_INFORMATION (class 80), as RAMMap reads it; needs SeProfileSingleProcessPrivilege */
    ULONG_PTR ZeroPageCount, FreePageCount, ModifiedPageCount, ModifiedNoWritePageCount, BadPageCount;
    ULONG_PTR PageCountByPriority[8], RepurposedPagesByPriority[8];
    ULONG_PTR ModifiedPageCountPageFile;
} MEMLISTS;

static int lists_ok;

static void enable_profile_privilege(void)
{
    HANDLE tok;
    TOKEN_PRIVILEGES tp;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    memset(&tp, 0, sizeof(tp));
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueA(NULL, "SeProfileSingleProcessPrivilege", &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(tok);
}

typedef struct {
    int64_t avail_mib, commit_mib, proc_commit_mib;
    int64_t standby_mib, modified_mib, free_mib;   /* -1 without the page lists */
} pcmem;

static pcmem pc_sample(void)
{
    pcmem s;
    PERFORMANCE_INFORMATION pi;
    PROCESS_MEMORY_COUNTERS_EX pmc;
    MEMLISTS ml;
    memset(&s, 0, sizeof(s));
    memset(&pi, 0, sizeof(pi));
    pi.cb = sizeof(pi);
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        s.avail_mib = (int64_t)((uint64_t)pi.PhysicalAvailable * pi.PageSize >> 20);
        s.commit_mib = (int64_t)((uint64_t)pi.CommitTotal * pi.PageSize >> 20);
    }
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc));
    s.proc_commit_mib = (int64_t)(pmc.PrivateUsage >> 20);
    s.standby_mib = s.modified_mib = s.free_mib = -1;
    memset(&ml, 0, sizeof(ml));
    if (NtQSI && NtQSI(80, &ml, sizeof(ml), NULL) >= 0) {
        uint64_t sb = 0;
        for (int i = 0; i < 8; i++) sb += ml.PageCountByPriority[i];
        s.standby_mib = (int64_t)(sb * PAGE >> 20);
        s.modified_mib = (int64_t)((uint64_t)ml.ModifiedPageCount * PAGE >> 20);
        s.free_mib = (int64_t)((uint64_t)(ml.FreePageCount + ml.ZeroPageCount) * PAGE >> 20);
        lists_ok = 1;
    }
    return s;
}

/* ---- the guest ---- */
static WHV_PARTITION_HANDLE part;
static uint8_t *ram;          /* view 1: what WHPX maps, as QEMU's (private: the VirtualAlloc'd block) */
static uint8_t *lib;          /* view 2 of the section (the library's); NULL for private RAM */
static uint64_t ram_size;
static HANDLE section;

static volatile LONG watchdog_armed;
static HANDLE watchdog_done;
static DWORD watchdog_ms;

static const char *current_method = "setup";

static DWORD WINAPI watchdog(void *arg)
{
    (void)arg;
    if (WaitForSingleObject(watchdog_done, watchdog_ms) == WAIT_TIMEOUT && InterlockedCompareExchange(&watchdog_armed, 0, 1)) {
        whv.CancelRunVirtualProcessor(part, 0, 0);
        /* a vCPU stuck inside the hypervisor on a host fault may not even take the cancel: report it and end */
        if (WaitForSingleObject(watchdog_done, 15000) == WAIT_TIMEOUT) {
            printf("\nHARD HANG: the guest did not come back after \"%s\", even when cancelled. This is the failure the\n"
                   "balloon must never cause; that method is unsafe on this PC.\n", current_method);
            printf("RESULT %s]}],\"hard_hang\":\"%s\",\"ok\":false}\n", result_json, current_method);
            fflush(stdout);
            ExitProcess(5);
        }
    }
    return 0;
}

/* Run the guest program over [gpa, gpa + pages * PAGE). Returns 0 and *sum on the OUT exit; 1 = HANG (cancelled by the
   watchdog); otherwise another exit reason (<0 = an API failure). */
#define RUN_HANG 1
static int guest_run(uint32_t gpa, uint32_t pages, int read, uint32_t value, uint32_t *sum, double *ms, unsigned *exit_reason)
{
    WHV_REGISTER_NAME names[] = { WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterRax, WHvX64RegisterRcx,
                                  WHvX64RegisterRdx, WHvX64RegisterRdi, WHvX64RegisterRbx };
    WHV_REGISTER_VALUE v[7];
    WHV_RUN_VP_EXIT_CONTEXT ex;
    HANDLE th;
    double t0;
    int rc;
    memset(v, 0, sizeof(v));
    v[0].Reg64 = CODE_GPA;
    v[1].Reg64 = 0x2;
    v[2].Reg64 = value;
    v[3].Reg64 = pages;
    v[4].Reg64 = read ? 1 : 0;
    v[5].Reg64 = gpa;
    if (FAILED(whv.SetVpRegisters(part, 0, names, 7, v))) return -1;
    /* generous: a first touch costs ~20-35 us a page on the PCs measured (docs/qemu.md of reims-vgpu); 4 s + 200 us a page */
    watchdog_ms = 4000 + pages / 5;
    ResetEvent(watchdog_done);
    InterlockedExchange(&watchdog_armed, 1);
    th = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    memset(&ex, 0, sizeof(ex));
    t0 = now_ms();
    rc = FAILED(whv.RunVirtualProcessor(part, 0, &ex, sizeof(ex))) ? -2 : 0;
    if (ms) *ms = now_ms() - t0;
    InterlockedExchange(&watchdog_armed, 0);
    SetEvent(watchdog_done);
    if (th) {
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
    }
    if (exit_reason) *exit_reason = (unsigned)ex.ExitReason;
    if (rc) return rc;
    if (ex.ExitReason == WHvRunVpExitReasonCanceled) return RUN_HANG;
    if (ex.ExitReason != WHvRunVpExitReasonX64IoPortAccess) return (int)ex.ExitReason ? (int)ex.ExitReason : -3;
    WHV_REGISTER_NAME rb = WHvX64RegisterRbx;
    WHV_REGISTER_VALUE vb;
    if (FAILED(whv.GetVpRegisters(part, 0, &rb, 1, &vb))) return -4;
    if (sum) *sum = (uint32_t)vb.Reg64;
    return 0;
}

static int setup_cpu(void)
{
    WHV_REGISTER_NAME names[] = { WHvX64RegisterCr0, WHvX64RegisterCs, WHvX64RegisterDs, WHvX64RegisterEs,
                                  WHvX64RegisterSs, WHvX64RegisterEfer };
    WHV_REGISTER_VALUE v[6];
    memset(v, 0, sizeof(v));
    v[0].Reg64 = 0x11;   /* PE | ET, no paging */
    v[1].Segment.Base = 0;
    v[1].Segment.Limit = 0xFFFFFFFF;
    v[1].Segment.Selector = 0x08;
    v[1].Segment.Attributes = 0xC09B;   /* code, present, 32-bit, 4K granularity */
    for (int i = 2; i < 5; i++) {
        v[i].Segment.Base = 0;
        v[i].Segment.Limit = 0xFFFFFFFF;
        v[i].Segment.Selector = 0x10;
        v[i].Segment.Attributes = 0xC093;   /* data */
    }
    v[5].Reg64 = 0;
    return SUCCEEDED(whv.SetVpRegisters(part, 0, names, 6, v));
}

/* resident pages of [p, p + bytes) in this process's working set */
static uint64_t resident(uint8_t *p, uint64_t bytes)
{
    uint64_t n = bytes / PAGE, got = 0;
    PSAPI_WORKING_SET_EX_INFORMATION *w = calloc((size_t)n, sizeof(*w));
    if (!w) return 0;
    for (uint64_t i = 0; i < n; i++) w[i].VirtualAddress = p + i * PAGE;
    if (QueryWorkingSetEx(GetCurrentProcess(), w, (DWORD)(n * sizeof(*w))))
        for (uint64_t i = 0; i < n; i++) got += w[i].VirtualAttributes.Valid;
    free(w);
    return got;
}

/* ---- the methods ---- */
enum method { M_DISCARD, M_RESET, M_OFFER, M_DECOMMIT, M_TRIM, M_TRIM_RESET, M_TRIM_HELD, M_UNMAP, M_EMPTY_WS, M_SETWS, M_COUNT };
static const char *mname[M_COUNT] = { "discard", "reset", "offer", "decommit", "trim", "trim-reset", "trim-held", "unmap",
                                      "empty-ws", "setws" };
/* which methods each backing runs, in order (the whole-process trims last: they empty every other slice too) */
static const int private_methods[] = { M_DISCARD, M_RESET, M_OFFER, M_DECOMMIT, M_TRIM, M_EMPTY_WS };
static const int section_methods[] = { M_TRIM, M_TRIM_RESET, M_TRIM_HELD, M_DISCARD, M_RESET, M_OFFER, M_DECOMMIT, M_UNMAP,
                                       M_EMPTY_WS, M_SETWS };

/* section: one view per slice in placeholders (so a slice can be unmapped alone, as QEMU could with placeholders);
   without VirtualAlloc2 (before 1803), one view and no unmap method */
static int split_views;
static uint64_t slice_bytes, head_bytes;

static DWORD last_err;

static int give_back(int m, uint8_t *p, SIZE_T len, uint32_t gpa)
{
    last_err = 0;
    switch (m) {
    case M_DISCARD: if (Discard) { DWORD r = Discard(p, len); last_err = r; return r == ERROR_SUCCESS; } return 0;
    case M_RESET:
    case M_TRIM_RESET:
        if (!VirtualAlloc(p, len, MEM_RESET, PAGE_READWRITE)) { last_err = GetLastError(); return 0; }
        VirtualUnlock(p, len);
        return 1;
    case M_OFFER: if (Offer) { DWORD r = Offer(p, len, 1 /* VmOfferPriorityVeryLow */); last_err = r; return r == ERROR_SUCCESS; } return 0;
    case M_DECOMMIT: if (!VirtualFree(p, len, MEM_DECOMMIT)) { last_err = GetLastError(); return 0; } return 1;
    case M_TRIM:
    case M_TRIM_HELD:
        if (VirtualUnlock(p, len)) return 1;
        last_err = GetLastError();
        return last_err == ERROR_NOT_LOCKED;   /* the documented "not locked: taken out of the working set" */
    case M_UNMAP:
        if (!split_views || !UnmapView2) return 0;
        if (FAILED(whv.UnmapGpaRange(part, gpa, len))) { last_err = 1; return 0; }
        if (!UnmapView2(GetCurrentProcess(), p, MEM_PRESERVE_PLACEHOLDER)) { last_err = GetLastError(); return 0; }
        return 1;
    case M_EMPTY_WS: if (!EmptyWorkingSet(GetCurrentProcess())) { last_err = GetLastError(); return 0; } return 1;
    case M_SETWS:
        if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0)) { last_err = GetLastError(); return 0; }
        return 1;
    }
    return 0;
}

static int take_back(int m, uint8_t *p, SIZE_T len, uint32_t gpa)
{
    switch (m) {
    case M_OFFER: { DWORD r = Reclaim(p, len); return r == ERROR_SUCCESS || r == ERROR_BUSY; }   /* BUSY = contents lost */
    case M_DECOMMIT: return VirtualAlloc(p, len, MEM_COMMIT, PAGE_READWRITE) == p;
    case M_UNMAP:
        if (MapView3(section, GetCurrentProcess(), p, (ULONG64)(p - ram), len, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) != p)
            return 0;
        return SUCCEEDED(whv.MapGpaRange(part, p, gpa, len, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
                                                            WHvMapGpaRangeFlagExecute));
    default: return 1;
    }
}

static int setup_ram(int use_section, uint64_t bytes)
{
    const WHV_MAP_GPA_RANGE_FLAGS rwx = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute;
    ram_size = bytes;
    lib = NULL;
    section = NULL;
    split_views = 0;
    if (!use_section) {
        ram = VirtualAlloc(NULL, (SIZE_T)ram_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);   /* = qemu_anon_ram_alloc */
        return ram && SUCCEEDED(whv.MapGpaRange(part, ram, 0, ram_size, rwx));
    }
    /* = qemu_win32_map_alloc: CreateFileMapping(INVALID_HANDLE_VALUE, PAGE_READWRITE) is SEC_COMMIT, committed whole */
    section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(ram_size >> 32), (DWORD)ram_size, NULL);
    if (!section) return 0;
    lib = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)ram_size);   /* the library's view */
    if (!lib) return 0;
    if (VAlloc2 && MapView3 && UnmapView2) {
        uint8_t *base = VAlloc2(GetCurrentProcess(), NULL, (SIZE_T)ram_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
        if (base) {
            /* split off the head and each slice, front first; the last piece is what remains */
            uint64_t off = 0;
            int ok = 1;
            while (ok && off < ram_size) {
                uint64_t len = off == 0 ? head_bytes : slice_bytes;
                if (off + len > ram_size) len = ram_size - off;
                if (off + len < ram_size && !VirtualFree(base + off, (SIZE_T)len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) ok = 0;
                if (ok && MapView3(section, GetCurrentProcess(), base + off, off, (SIZE_T)len, MEM_REPLACE_PLACEHOLDER,
                                   PAGE_READWRITE, NULL, 0) != base + off) ok = 0;
                if (ok && FAILED(whv.MapGpaRange(part, base + off, off, len, rwx))) ok = 0;
                off += len;
            }
            if (ok) {
                ram = base;
                split_views = 1;
                return 1;
            }
            printf("placeholder views refused (%lu): run again with --private, or report this line\n", GetLastError());
            return 0;
        }
    }
    ram = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)ram_size);
    return ram && SUCCEEDED(whv.MapGpaRange(part, ram, 0, ram_size, rwx));
}

static void teardown(void)
{
    if (part) whv.DeletePartition(part);
    part = NULL;
    if (section) {
        if (split_views) {
            for (uint64_t off = 0; off < ram_size;) {
                uint64_t len = off == 0 ? head_bytes : slice_bytes;
                if (off + len > ram_size) len = ram_size - off;
                UnmapViewOfFile(ram + off);
                off += len;
            }
            VirtualFree(ram, 0, MEM_RELEASE);   /* the placeholders (best effort; the process ends next anyway) */
        } else if (ram) {
            UnmapViewOfFile(ram);
        }
        if (lib) UnmapViewOfFile(lib);
        CloseHandle(section);
    } else if (ram) {
        VirtualFree(ram, 0, MEM_RELEASE);
    }
    ram = lib = NULL;
    section = NULL;
}

/* a method passes when Windows took the pages back, and the guest ran, unhung, coherent through every view */
typedef struct {
    int called, hang, guest_ok, g2h, h2g, g2lib, lib2g;
    uint64_t before, after, back;
    double ms, retouch_ms;
    const char *saw;
    pcmem s0, s1;
    unsigned exit_reason;
    DWORD err;
} mres;

static const char *verdict(const mres *r)
{
    if (!r->called) return "refused";
    if (r->hang) return "HANG";
    if (!r->guest_ok || !r->g2h || !r->h2g || (lib && (!r->g2lib || !r->lib2g))) return "BROKEN";
    if (r->after * 4 >= r->before) return "kept";
    return "PASS";
}

static int backings_done;

static int run_backing(int use_section, uint64_t mib, DWORD settle_ms, int touch_decommitted, const char **recommend)
{
    const int *list = use_section ? section_methods : private_methods;
    const int n = use_section ? (int)(sizeof(section_methods) / sizeof(*section_methods))
                              : (int)(sizeof(private_methods) / sizeof(*private_methods));
    const uint32_t pages = (uint32_t)(mib * 256);
    uint32_t slice = pages / (uint32_t)(n + 1), sum = 0;
    int pass_trim = 0, pass_trim_reset = 0, ok_any = 0;
    UINT32 one = 1;
    double t;
    int rc;

    slice &= ~15u;   /* 64 KiB multiples: the placeholder views */
    slice_bytes = (uint64_t)slice * PAGE;
    head_bytes = DATA_GPA;
    printf("\n== %s RAM (%s), %llu MiB, %d slices of %u pages ==\n", use_section ? "section" : "private",
           use_section ? "share=on: CreateFileMapping + a second view, as QEMU + reims-vgpu" : "share=off: VirtualAlloc",
           (unsigned long long)mib, n, slice);
    jappend("%s{\"backing\":\"%s\"", backings_done++ ? "," : "", use_section ? "section" : "private");

    if (FAILED(whv.CreatePartition(&part)) ||
        FAILED(whv.SetPartitionProperty(part, WHvPartitionPropertyCodeProcessorCount, &one, sizeof(one))) ||
        FAILED(whv.SetupPartition(part)) || FAILED(whv.CreateVirtualProcessor(part, 0, 0))) {
        printf("cannot create a partition (another hypervisor user? Hyper-V settings?)\n");
        jappend(",\"error\":\"partition\"}");
        teardown();
        return 0;
    }
    if (!setup_ram(use_section, DATA_GPA + mib * 1024 * 1024)) {
        printf("cannot set up guest RAM (%lu)\n", GetLastError());
        jappend(",\"error\":\"map\"}");
        teardown();
        return 0;
    }
    memcpy(ram + CODE_GPA, guest_code, sizeof(guest_code));
    if (!setup_cpu()) {
        printf("cannot set up the vCPU\n");
        jappend(",\"error\":\"vcpu\"}");
        teardown();
        return 0;
    }
    t = now_ms();
    rc = guest_run(DATA_GPA, pages, 0, 0xA5A5A5A5u, NULL, NULL, NULL);
    printf("guest wrote %u pages in %.0f ms (rc %d)\n", pages, now_ms() - t, rc);
    rc |= guest_run(DATA_GPA, pages, 1, 0, &sum, NULL, NULL);
    if (rc || sum != pages * 0xA5A5A5A5u) {
        printf("the guest does not run correctly (rc %d, sum %08x): stopping\n", rc, sum);
        jappend(",\"error\":\"guest\"}");
        teardown();
        return 0;
    }
    jappend(",\"split_views\":%d,\"slice_pages\":%u,\"methods\":[", split_views, slice);

    printf("%-10s %8s %9s %10s %7s %7s %7s %7s %6s %5s %5s %5s %5s %9s  %s\n", "method", "call ms", "res left",
           "avail +MiB", "commit-", "standby", "modif.", "free", "guest", "g>h", "h>g", "g>lib", "lib>g", "retouch", "verdict");
    for (int i = 0; i < n; i++) {
        const int m = list[i];
        const uint32_t gpa = DATA_GPA + (uint32_t)i * slice * PAGE;
        uint8_t *p = ram + gpa;
        const SIZE_T len = (SIZE_T)slice * PAGE;
        const uint32_t pat = 0xA5000000u + (uint32_t)i;
        mres r;
        memset(&r, 0, sizeof(r));
        r.saw = "-";

        if (m == M_UNMAP && !split_views) {
            printf("%-10s (needs placeholder views: Windows 10 1803+)\n", mname[m]);
            jappend("%s{\"m\":\"%s\",\"skipped\":1}", i ? "," : "", mname[m]);
            continue;
        }
        current_method = mname[m];
        /* the slice: resident, known contents */
        guest_run(gpa, slice, 0, pat, NULL, NULL, NULL);
        if (m == M_TRIM_HELD && lib) {   /* a live library buffer: view 2 maps and touches the pages */
            volatile uint32_t acc = 0;
            for (uint32_t k = 0; k < slice; k++) acc += *(volatile uint32_t *)(lib + gpa + (uint64_t)k * PAGE);
            (void)acc;
        }
        r.before = resident(p, len);
        r.s0 = pc_sample();
        t = now_ms();
        r.called = give_back(m, p, len, gpa);
        r.ms = now_ms() - t;
        r.err = last_err;
        if (r.called) {
            Sleep(settle_ms);
            r.after = m == M_UNMAP ? 0 : resident(p, len);
            r.s1 = pc_sample();
            if (take_back(m, p, len, gpa)) {
                /* the guest reads the slice: does it come back, and with what? */
                rc = guest_run(gpa, slice, 1, 0, &sum, &r.retouch_ms, &r.exit_reason);
                r.hang = rc == RUN_HANG;
                if (rc == 0) {
                    r.guest_ok = 1;
                    r.saw = sum == 0 ? "zeroes" : sum == slice * pat ? "old" : "mixed";
                }
                /* coherence: guest -> view 1 and view 2 */
                if (r.guest_ok && guest_run(gpa, slice, 0, 0x5A5A0000u + (uint32_t)i, NULL, NULL, NULL) == 0) {
                    r.g2h = r.g2lib = 1;
                    for (uint32_t k = 0; k < slice; k++) {
                        if (*(volatile uint32_t *)(p + (uint64_t)k * PAGE) != 0x5A5A0000u + (uint32_t)i) r.g2h = 0;
                        if (lib && *(volatile uint32_t *)(lib + gpa + (uint64_t)k * PAGE) != 0x5A5A0000u + (uint32_t)i) r.g2lib = 0;
                    }
                }
                /* view 1 -> guest */
                if (r.guest_ok) {
                    for (uint32_t k = 0; k < slice; k++) *(volatile uint32_t *)(p + (uint64_t)k * PAGE) = 0x3C3C0000u + (uint32_t)i;
                    if (guest_run(gpa, slice, 1, 0, &sum, NULL, NULL) == 0 && sum == slice * (0x3C3C0000u + (uint32_t)i)) r.h2g = 1;
                }
                /* view 2 -> guest */
                if (r.guest_ok && lib) {
                    for (uint32_t k = 0; k < slice; k++) *(volatile uint32_t *)(lib + gpa + (uint64_t)k * PAGE) = 0x6C6C0000u + (uint32_t)i;
                    if (guest_run(gpa, slice, 1, 0, &sum, NULL, NULL) == 0 && sum == slice * (0x6C6C0000u + (uint32_t)i)) r.lib2g = 1;
                }
                r.back = resident(p, len);
            }
        }
        {
            const char *v = verdict(&r);
            const double mib_slice = (double)len / 1048576.0;
            printf("%-10s %8.2f %4llu/%-4u %10lld %7lld %7lld %7lld %7lld %6s %5s %5s %5s %5s %6.1f ms  %s",
                   mname[m], r.ms, (unsigned long long)r.after, slice, (long long)(r.s1.avail_mib - r.s0.avail_mib),
                   (long long)(r.s0.commit_mib - r.s1.commit_mib),
                   r.s0.standby_mib < 0 ? 0LL : (long long)(r.s1.standby_mib - r.s0.standby_mib),
                   r.s0.modified_mib < 0 ? 0LL : (long long)(r.s1.modified_mib - r.s0.modified_mib),
                   r.s0.free_mib < 0 ? 0LL : (long long)(r.s1.free_mib - r.s0.free_mib),
                   r.called ? (r.hang ? "HANG" : r.guest_ok ? r.saw : "NO") : "n/a", r.g2h ? "ok" : "BAD", r.h2g ? "ok" : "BAD",
                   lib ? (r.g2lib ? "ok" : "BAD") : "-", lib ? (r.lib2g ? "ok" : "BAD") : "-", r.retouch_ms, v);
            if (!r.called) printf(" (error %lu)", (unsigned long)r.err);
            if (r.called && !r.guest_ok && !r.hang) printf(" (exit 0x%x)", r.exit_reason);
            printf("\n");
            jappend("%s{\"m\":\"%s\",\"verdict\":\"%s\",\"called\":%d,\"err\":%lu,\"ms\":%.2f,\"before\":%llu,\"after\":%llu,"
                    "\"avail_gain_mib\":%lld,\"commit_freed_mib\":%lld,\"proc_commit_freed_mib\":%lld,\"standby_mib\":%lld,"
                    "\"modified_mib\":%lld,\"free_mib\":%lld,\"hang\":%d,\"guest_ok\":%d,\"exit\":%u,\"saw\":\"%s\",\"g2h\":%d,"
                    "\"h2g\":%d,\"g2lib\":%d,\"lib2g\":%d,\"retouch_ms\":%.1f,\"retouch_ms_per_mib\":%.2f,\"back\":%llu}",
                    i ? "," : "", mname[m], v, r.called, (unsigned long)r.err, r.ms, (unsigned long long)r.before,
                    (unsigned long long)r.after, (long long)(r.s1.avail_mib - r.s0.avail_mib),
                    (long long)(r.s0.commit_mib - r.s1.commit_mib), (long long)(r.s0.proc_commit_mib - r.s1.proc_commit_mib),
                    r.s0.standby_mib < 0 ? -1LL : (long long)(r.s1.standby_mib - r.s0.standby_mib),
                    r.s0.modified_mib < 0 ? -1LL : (long long)(r.s1.modified_mib - r.s0.modified_mib),
                    r.s0.free_mib < 0 ? -1LL : (long long)(r.s1.free_mib - r.s0.free_mib), r.hang, r.guest_ok, r.exit_reason,
                    r.saw, r.g2h, r.h2g, r.g2lib, r.lib2g, r.retouch_ms, r.retouch_ms / mib_slice, (unsigned long long)r.back);
            if (!strcmp(v, "PASS")) {
                ok_any = 1;
                if (m == M_TRIM) pass_trim = 1;
                if (m == M_TRIM_RESET) pass_trim_reset = 1;
            }
            if (r.hang) {   /* the vCPU was cancelled mid-loop: put the slice back in a known state for the next one */
                take_back(m, p, len, gpa);
            }
        }
    }
    jappend("]");

    if (touch_decommitted && !use_section) {
        /* the last slice: decommit and let the guest touch it WITHOUT committing first */
        uint32_t gpa = DATA_GPA + (uint32_t)n * slice * PAGE;
        unsigned er = 0;
        VirtualFree(ram + gpa, (SIZE_T)slice * PAGE, MEM_DECOMMIT);
        rc = guest_run(gpa, 1, 1, 0, &sum, NULL, &er);
        printf("guest touching decommitted memory: %s (exit reason 0x%x)\n",
               rc == 0 ? "read it (the hypervisor gave it a page)" : rc == RUN_HANG ? "HUNG" : "stopped with an exit QEMU would not expect", er);
        jappend(",\"touch_decommitted\":{\"rc\":%d,\"exit\":%u}", rc, er);
        VirtualAlloc(ram + gpa, (SIZE_T)slice * PAGE, MEM_COMMIT, PAGE_READWRITE);
    }
    jappend("}");
    teardown();
    if (use_section) *recommend = pass_trim_reset && pass_trim ? "trim-reset" : pass_trim ? "trim" : "off";
    return ok_any;
}

int main(int argc, char **argv)
{
    uint64_t mib = 1024;
    int touch_decommitted = 0, want_private = 1, want_section = 1, ok = 0;
    DWORD settle_ms = 1500;
    const char *recommend = "off";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--touch-decommitted")) touch_decommitted = 1;
        else if (!strcmp(argv[i], "--section")) want_private = 0;
        else if (!strcmp(argv[i], "--private")) want_section = 0;
        else if (!strcmp(argv[i], "--settle") && i + 1 < argc) settle_ms = (DWORD)atoi(argv[++i]);
        else if (atoi(argv[i]) >= 64 && atoi(argv[i]) <= 8192) mib = (uint64_t)atoi(argv[i]);
        else {
            fprintf(stderr, "usage: whp_memprobe [64..8192 MiB, default 1024] [--section | --private] [--settle MS] [--touch-decommitted]\n");
            return 2;
        }
    }
    OSVERSIONINFOW ov;
    memset(&ov, 0, sizeof(ov));
    ov.dwOSVersionInfoSize = sizeof(ov);
    typedef LONG (WINAPI *pRtlGetVersion)(OSVERSIONINFOW *);
    pRtlGetVersion rgv = (pRtlGetVersion)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (rgv) rgv(&ov);
    printf("whp_memprobe: Windows %lu.%lu build %lu, %llu MiB of guest RAM, settle %lu ms\n", ov.dwMajorVersion,
           ov.dwMinorVersion, ov.dwBuildNumber, (unsigned long long)mib, (unsigned long)settle_ms);
    jappend("{\"version\":2,\"build\":%lu,\"mib\":%llu,\"settle_ms\":%lu", ov.dwBuildNumber, (unsigned long long)mib,
            (unsigned long)settle_ms);

    if (!load_apis()) {
        printf("WinHvPlatform.dll not found: turn on \"Windows Hypervisor Platform\" (optional features) and retry\n");
        printf("RESULT %s,\"error\":\"no WHP\"}\n", result_json);
        return 3;
    }
    WHV_CAPABILITY cap;
    UINT32 w = 0;
    memset(&cap, 0, sizeof(cap));
    if (FAILED(whv.GetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof(cap), &w)) || !cap.HypervisorPresent) {
        printf("the hypervisor is not running\nRESULT %s,\"error\":\"no hypervisor\"}\n", result_json);
        return 3;
    }
    enable_profile_privilege();
    watchdog_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    pc_sample();
    printf("page lists (standby/modified/free): %s\n", lists_ok ? "readable" : "not readable (run as administrator to see them)");
    jappend(",\"discard_api\":%s,\"offer_api\":%s,\"placeholder_api\":%s,\"lists\":%s,\"backings\":[",
            Discard ? "true" : "false", Offer ? "true" : "false", VAlloc2 && MapView3 && UnmapView2 ? "true" : "false",
            lists_ok ? "true" : "false");

    if (want_private) ok |= run_backing(0, mib, settle_ms, touch_decommitted, &recommend);
    if (want_section) ok |= run_backing(1, mib, settle_ms, 0, &recommend);
    jappend("]");

    printf("\ncolumns: res left = pages of the slice still in the working set after the call; avail/standby/modified/free =\n"
           "change of the PC's memory over the settle time (noisy: other programs run too); commit- = commit charge freed;\n"
           "guest = what the guest read back (HANG: it did not come back, the vCPU was cancelled); g>h, h>g, g>lib, lib>g =\n"
           "coherence through QEMU's view and the library's view; retouch = the guest's read of the slice afterwards.\n");
    if (want_section)
        printf("\nWSM's RAM is a section (share=on). Recommended wsm-bus-pci balloon= mode on this PC: %s\n"
               "  (wsm memory release %s on Windows, then restart macOS; `wsmg memory enable` in macOS)\n", recommend, recommend);
    printf("RESULT %s,\"recommend\":\"%s\",\"ok\":%s}\n", result_json, want_section ? recommend : "", ok ? "true" : "false");
    return ok ? 0 : 1;
}
