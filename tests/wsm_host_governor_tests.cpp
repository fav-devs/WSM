// Real Windows round trip, no VM: a busy child process is capped live through the job object, then released.
#include "wsm/host_governor.hpp"
#include <iostream>
#include <thread>
using namespace wsm::runtime::hostres;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
static double measure(ProcessLimiter& l, int ms) { l.cpu_cores(); Sleep(ms); return l.cpu_cores(); }
int main() {
    wchar_t cmd[] = L"powershell.exe -NoProfile -Command \"while($true){}\"";
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { std::cerr << "cannot start the busy process\n"; return 1; }
    // Like QEMU under wsmd: already inside a job object, so the governor's job has to nest.
    HANDLE outer = CreateJobObjectW(nullptr, nullptr);
    CHECK(outer && AssignProcessToJobObject(outer, pi.hProcess));
    Sleep(1500);
    {
        ProcessLimiter l;
        const int host = ProcessLimiter::host_logical();
        CHECK(l.apply(pi.dwProcessId, plan_for(Mode::Unlimited, false), 1));
        const double free_run = measure(l, 2000);
        std::cout << "uncapped: " << free_run << " cores\n";
        CHECK(free_run > 0.6);
        // cap to 25 % of one vCPU's worth (vcpus=1, cap 25 %): job rate = 25/host % of the host = 0.25 core
        Plan p{25, Priority::BelowNormal, true};
        CHECK(l.apply(pi.dwProcessId, p, 1));
        CHECK(l.cpu_cap_ok());
        CHECK(l.applied_rate() == job_cpu_rate(25, 1, host));
        const double capped = measure(l, 3000);
        std::cout << "capped to 0.25 core: " << capped << " cores\n";
        CHECK(capped < 0.45);
        CHECK(GetPriorityClass(pi.hProcess) == BELOW_NORMAL_PRIORITY_CLASS);
        // lift the cap live
        CHECK(l.apply(pi.dwProcessId, plan_for(Mode::Unlimited, false), 1));
        const double again = measure(l, 2000);
        std::cout << "released: " << again << " cores\n";
        CHECK(again > 0.6);
        CHECK(GetPriorityClass(pi.hProcess) == NORMAL_PRIORITY_CLASS);
        // switching to another pid detaches cleanly; the limits stay on the old process
        CHECK(!l.apply(0, {}, 1));
    }
    TerminateProcess(pi.hProcess, 0); CloseHandle(outer); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (!failures) std::cout << "wsm_host_governor_tests: all passed\n";
    return failures ? 1 : 0;
}
