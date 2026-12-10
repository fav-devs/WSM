/*
 * whp_memprobe - can Windows take memory back from behind a RUNNING Hyper-V (WHPX) guest? (docs/adaptive-memory.md)
 *
 * Adaptive memory needs QEMU (accel=whpx) to drop the Windows memory behind guest pages that the Mac's balloon gave up,
 * while the VM keeps running. The WHP documentation says guest RAM is ordinary, unpinned process memory, but not what
 * happens when it is discarded or decommitted while mapped. This program finds out on the PC it runs on, with a tiny
 * guest of its own (no QEMU, no macOS, nothing installed, nothing changed on the system):
 *
 *   1. a WHP partition with N MiB of guest RAM from VirtualAlloc (exactly how QEMU allocates it), one vCPU, a 30-byte
 *      32-bit guest program that writes or sums the first dword of every page;
 *   2. the guest touches all of it; we count the resident pages (QueryWorkingSetEx) and the process's commit;
 *   3. for each way of giving memory back (DiscardVirtualMemory, MEM_RESET + VirtualUnlock, OfferVirtualMemory,
 *      MEM_DECOMMIT + MEM_COMMIT) on its own slice of guest RAM:
 *        - give the slice back; count what left the working set (and the commit);
 *        - [decommit only] commit it again before the guest may touch it (that is how QEMU does it);
 *        - the guest reads the slice (it must still run) and we note whether it saw zeroes or the old data;
 *        - COHERENCE: the guest writes a new pattern and the host must read it through its own mapping, then the host
 *          writes one and the guest must read it. A stale hypervisor mapping would show here as a mismatch.
 *   4. optional (--touch-decommitted): what the guest gets when it touches decommitted memory (QEMU would see an
 *      unexpected memory exit; the balloon never lets this happen).
 *
 * Build (MSYS2 / mingw, or on Linux):  x86_64-w64-mingw32-gcc -O2 -Wall -o whp_memprobe.exe whp_memprobe.c
 * Run (Windows with "Windows Hypervisor Platform" on, no admin needed):  whp_memprobe.exe [MiB, default 512] [--touch-decommitted]
 * Output: a table, then one line starting with RESULT (JSON) to paste back.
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

/* ---- WinHvPlatform.dll, loaded at run time (so the program says "not enabled" instead of failing to start) ---- */
typedef HRESULT (WINAPI *pGetCapability)(WHV_CAPABILITY_CODE, VOID *, UINT32, UINT32 *);
typedef HRESULT (WINAPI *pCreatePartition)(WHV_PARTITION_HANDLE *);
typedef HRESULT (WINAPI *pSetupPartition)(WHV_PARTITION_HANDLE);
typedef HRESULT (WINAPI *pDeletePartition)(WHV_PARTITION_HANDLE);
typedef HRESULT (WINAPI *pSetPartitionProperty)(WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY_CODE, const VOID *, UINT32);
typedef HRESULT (WINAPI *pMapGpaRange)(WHV_PARTITION_HANDLE, VOID *, WHV_GUEST_PHYSICAL_ADDRESS, UINT64, WHV_MAP_GPA_RANGE_FLAGS);
typedef HRESULT (WINAPI *pCreateVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
typedef HRESULT (WINAPI *pRunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32);
typedef HRESULT (WINAPI *pSetVpRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32, const WHV_REGISTER_VALUE *);
typedef HRESULT (WINAPI *pGetVpRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32, WHV_REGISTER_VALUE *);
typedef ULONG (WINAPI *pDiscardVirtualMemory)(PVOID, SIZE_T);
typedef DWORD (WINAPI *pOfferVirtualMemory)(PVOID, SIZE_T, DWORD);
typedef DWORD (WINAPI *pReclaimVirtualMemory)(PVOID, SIZE_T);

static struct {
    pGetCapability GetCapability;
    pCreatePartition CreatePartition;
    pSetupPartition SetupPartition;
    pDeletePartition DeletePartition;
    pSetPartitionProperty SetPartitionProperty;
    pMapGpaRange MapGpaRange;
    pCreateVirtualProcessor CreateVirtualProcessor;
    pRunVirtualProcessor RunVirtualProcessor;
    pSetVpRegisters SetVpRegisters;
    pGetVpRegisters GetVpRegisters;
    FARPROC AdviseGpaRange;
} whv;
static pDiscardVirtualMemory Discard;
static pOfferVirtualMemory Offer;
static pReclaimVirtualMemory Reclaim;

static WHV_PARTITION_HANDLE part;
static uint8_t *ram;          /* host view of guest RAM [0, ram_size) */
static uint64_t ram_size;
static char result_json[8192];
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

static int load_whv(void)
{
    HMODULE m = LoadLibraryA("WinHvPlatform.dll");
    if (!m) return 0;
#define L(name) if (!(whv.name = (p##name)(void *)GetProcAddress(m, "WHv" #name))) return 0
    L(GetCapability); L(CreatePartition); L(SetupPartition); L(DeletePartition); L(SetPartitionProperty);
    L(MapGpaRange); L(CreateVirtualProcessor); L(RunVirtualProcessor);
#undef L
    whv.SetVpRegisters = (pSetVpRegisters)(void *)GetProcAddress(m, "WHvSetVirtualProcessorRegisters");
    whv.GetVpRegisters = (pGetVpRegisters)(void *)GetProcAddress(m, "WHvGetVirtualProcessorRegisters");
    whv.AdviseGpaRange = GetProcAddress(m, "WHvAdviseGpaRange");
    HMODULE k = GetModuleHandleA("kernel32.dll");
    Discard = (pDiscardVirtualMemory)(void *)GetProcAddress(k, "DiscardVirtualMemory");
    Offer = (pOfferVirtualMemory)(void *)GetProcAddress(k, "OfferVirtualMemory");
    Reclaim = (pReclaimVirtualMemory)(void *)GetProcAddress(k, "ReclaimVirtualMemory");
    return whv.SetVpRegisters && whv.GetVpRegisters;
}

/* Run the guest program over [gpa, gpa + pages * PAGE). Returns 0 and *sum on the OUT exit; otherwise the exit reason. */
static int guest_run(uint32_t gpa, uint32_t pages, int read, uint32_t value, uint32_t *sum, WHV_RUN_VP_EXIT_CONTEXT *exit_out)
{
    WHV_REGISTER_NAME names[] = { WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterRax, WHvX64RegisterRcx,
                                  WHvX64RegisterRdx, WHvX64RegisterRdi, WHvX64RegisterRbx };
    WHV_REGISTER_VALUE v[7];
    memset(v, 0, sizeof(v));
    v[0].Reg64 = CODE_GPA;
    v[1].Reg64 = 0x2;
    v[2].Reg64 = value;
    v[3].Reg64 = pages;
    v[4].Reg64 = read ? 1 : 0;
    v[5].Reg64 = gpa;
    if (FAILED(whv.SetVpRegisters(part, 0, names, 7, v))) return -1;
    WHV_RUN_VP_EXIT_CONTEXT ex;
    for (;;) {
        memset(&ex, 0, sizeof(ex));
        if (FAILED(whv.RunVirtualProcessor(part, 0, &ex, sizeof(ex)))) return -2;
        if (exit_out) *exit_out = ex;
        if (ex.ExitReason == WHvRunVpExitReasonX64IoPortAccess) break;
        return (int)ex.ExitReason ? (int)ex.ExitReason : -3;
    }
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

/* resident pages of [p, p + bytes) */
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

static uint64_t commit_mib(void)
{
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc));
    return pmc.PrivateUsage >> 20;
}

enum method { M_DISCARD, M_RESET, M_OFFER, M_DECOMMIT, M_COUNT };
static const char *mname[M_COUNT] = { "discard", "reset+unlock", "offer/reclaim", "decommit/commit" };

static int give_back(int m, uint8_t *p, SIZE_T len)
{
    switch (m) {
    case M_DISCARD: return Discard && Discard(p, len) == ERROR_SUCCESS;
    case M_RESET: if (!VirtualAlloc(p, len, MEM_RESET, PAGE_READWRITE)) return 0; VirtualUnlock(p, len); return 1;
    case M_OFFER: return Offer && Offer(p, len, 1 /* VmOfferPriorityVeryLow */) == ERROR_SUCCESS;
    case M_DECOMMIT: return VirtualFree(p, len, MEM_DECOMMIT) != 0;
    }
    return 0;
}

static int take_back(int m, uint8_t *p, SIZE_T len)
{
    switch (m) {
    case M_OFFER: { DWORD r = Reclaim(p, len); return r == ERROR_SUCCESS || r == ERROR_BUSY; }   /* BUSY = contents lost */
    case M_DECOMMIT: return VirtualAlloc(p, len, MEM_COMMIT, PAGE_READWRITE) == p;
    default: return 1;
    }
}

int main(int argc, char **argv)
{
    uint64_t mib = 512;
    int touch_decommitted = 0, ok_any = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--touch-decommitted")) touch_decommitted = 1;
        else if (atoi(argv[i]) >= 64 && atoi(argv[i]) <= 2048) mib = (uint64_t)atoi(argv[i]);
        else { fprintf(stderr, "usage: whp_memprobe [64..2048 MiB, default 512] [--touch-decommitted]\n"); return 2; }
    }
    OSVERSIONINFOW ov;
    memset(&ov, 0, sizeof(ov));
    ov.dwOSVersionInfoSize = sizeof(ov);
    typedef LONG (WINAPI *pRtlGetVersion)(OSVERSIONINFOW *);
    pRtlGetVersion rgv = (pRtlGetVersion)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (rgv) rgv(&ov);
    printf("whp_memprobe: Windows %lu.%lu build %lu, %llu MiB of guest RAM\n", ov.dwMajorVersion, ov.dwMinorVersion,
           ov.dwBuildNumber, (unsigned long long)mib);
    jappend("{\"build\":%lu,\"mib\":%llu", ov.dwBuildNumber, (unsigned long long)mib);

    if (!load_whv()) {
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
    jappend(",\"discard_api\":%s,\"offer_api\":%s,\"advise_api\":%s", Discard ? "true" : "false", Offer ? "true" : "false",
            whv.AdviseGpaRange ? "true" : "false");

    UINT32 one = 1;
    if (FAILED(whv.CreatePartition(&part)) ||
        FAILED(whv.SetPartitionProperty(part, WHvPartitionPropertyCodeProcessorCount, &one, sizeof(one))) ||
        FAILED(whv.SetupPartition(part)) || FAILED(whv.CreateVirtualProcessor(part, 0, 0))) {
        printf("cannot create a partition (another hypervisor user? Hyper-V settings?)\nRESULT %s,\"error\":\"partition\"}\n", result_json);
        return 3;
    }
    ram_size = DATA_GPA + mib * 1024 * 1024;
    ram = VirtualAlloc(NULL, (SIZE_T)ram_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);   /* = QEMU's qemu_anon_ram_alloc */
    if (!ram || FAILED(whv.MapGpaRange(part, ram, 0, ram_size, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
                                                                  WHvMapGpaRangeFlagExecute))) {
        printf("cannot map guest RAM\nRESULT %s,\"error\":\"map\"}\n", result_json);
        return 3;
    }
    memcpy(ram + CODE_GPA, guest_code, sizeof(guest_code));
    if (!setup_cpu()) {
        printf("cannot set up the vCPU\nRESULT %s,\"error\":\"vcpu\"}\n", result_json);
        return 3;
    }

    const uint32_t pages = (uint32_t)(mib * 256), slice = pages / (M_COUNT + 1);
    uint32_t sum = 0;
    double t = now_ms();
    int rc = guest_run(DATA_GPA, pages, 0, 0xA5A5A5A5u, NULL, NULL);
    printf("guest wrote %u pages in %.0f ms (rc %d)\n", pages, now_ms() - t, rc);
    rc |= guest_run(DATA_GPA, pages, 1, 0, &sum, NULL);
    if (rc || sum != pages * 0xA5A5A5A5u) {
        printf("the guest does not run correctly (rc %d, sum %08x): stopping\nRESULT %s,\"error\":\"guest\"}\n", rc, sum, result_json);
        return 4;
    }
    uint64_t all = resident(ram + DATA_GPA, (uint64_t)pages * PAGE);
    printf("resident after the guest touched everything: %llu of %u pages, commit %llu MiB\n\n", (unsigned long long)all,
           pages, (unsigned long long)commit_mib());
    jappend(",\"resident_all\":%llu,\"pages\":%u,\"methods\":[", (unsigned long long)all, pages);

    printf("%-16s %9s %9s %10s %9s %8s %8s %8s %9s\n", "method", "call ms", "resident", "commit -", "guest ok", "saw", "g->h", "h->g",
           "back res");
    for (int m = 0; m < M_COUNT; m++) {
        uint32_t gpa = DATA_GPA + (uint32_t)m * slice * PAGE;
        uint8_t *p = ram + gpa;
        SIZE_T len = (SIZE_T)slice * PAGE;
        uint64_t before = resident(p, len), c0 = commit_mib();
        const char *saw = "-";
        int called, guest_ok = 0, g2h = 0, h2g = 0;
        uint64_t after = before, back = 0, c1 = c0;
        double ms;

        t = now_ms();
        called = give_back(m, p, len);
        ms = now_ms() - t;
        if (called) {
            after = resident(p, len);
            c1 = commit_mib();
            if (take_back(m, p, len)) {
                /* the guest reads the slice: still running? zeroes or the old data? */
                if (guest_run(gpa, slice, 1, 0, &sum, NULL) == 0) {
                    guest_ok = 1;
                    saw = sum == 0 ? "zeroes" : sum == slice * 0xA5A5A5A5u ? "old" : "mixed";
                }
                /* coherence both ways */
                if (guest_ok && guest_run(gpa, slice, 0, 0x5A5A0000u + (uint32_t)m, NULL, NULL) == 0) {
                    g2h = 1;
                    for (uint32_t i = 0; i < slice; i++)
                        if (*(volatile uint32_t *)(p + (uint64_t)i * PAGE) != 0x5A5A0000u + (uint32_t)m) { g2h = 0; break; }
                }
                for (uint32_t i = 0; i < slice; i++) *(volatile uint32_t *)(p + (uint64_t)i * PAGE) = 0x3C3C0000u + (uint32_t)m;
                if (guest_run(gpa, slice, 1, 0, &sum, NULL) == 0 && sum == slice * (0x3C3C0000u + (uint32_t)m)) h2g = 1;
                back = resident(p, len);
            }
        }
        printf("%-16s %9.2f %4llu/%-4u %8lld M %9s %8s %8s %8s %4llu/%-4u\n", mname[m], ms, (unsigned long long)after, slice,
               (long long)c0 - (long long)c1, called ? (guest_ok ? "yes" : "NO") : "n/a", saw, g2h ? "ok" : "BAD", h2g ? "ok" : "BAD",
               (unsigned long long)back, slice);
        jappend("%s{\"m\":\"%s\",\"called\":%d,\"ms\":%.2f,\"before\":%llu,\"after\":%llu,\"commit_freed_mib\":%lld,"
                "\"guest_ok\":%d,\"saw\":\"%s\",\"g2h\":%d,\"h2g\":%d,\"back\":%llu}",
                m ? "," : "", mname[m], called, ms, (unsigned long long)before, (unsigned long long)after,
                (long long)c0 - (long long)c1, guest_ok, saw, g2h, h2g, (unsigned long long)back);
        if (called && guest_ok && g2h && h2g && after < before / 4) ok_any = 1;
    }
    jappend("]");

    if (touch_decommitted) {
        /* the last slice: decommit and let the guest touch it WITHOUT committing first */
        uint32_t gpa = DATA_GPA + (uint32_t)M_COUNT * slice * PAGE;
        WHV_RUN_VP_EXIT_CONTEXT ex;
        memset(&ex, 0, sizeof(ex));
        VirtualFree(ram + gpa, (SIZE_T)slice * PAGE, MEM_DECOMMIT);
        rc = guest_run(gpa, 1, 1, 0, &sum, &ex);
        printf("\nguest touching decommitted memory: %s (exit reason 0x%x)\n",
               rc == 0 ? "read it (the hypervisor gave it a page)" : "stopped with an exit QEMU would not expect", (unsigned)ex.ExitReason);
        jappend(",\"touch_decommitted\":{\"rc\":%d,\"exit\":%u}", rc, (unsigned)ex.ExitReason);
        VirtualAlloc(ram + gpa, (SIZE_T)slice * PAGE, MEM_COMMIT, PAGE_READWRITE);
    }

    printf("\nverdict: %s\n", ok_any ? "at least one method returns memory while the guest keeps running correctly"
                                      : "no method returned memory safely on this PC");
    printf("RESULT %s,\"ok\":%s}\n", result_json, ok_any ? "true" : "false");
    whv.DeletePartition(part);
    return ok_any ? 0 : 1;
}
