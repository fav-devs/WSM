#pragma once
// Applies a hostres::Plan to a running process (QEMU) live: a job-object hard CPU cap, the priority class and
// EcoQoS. Nothing here restarts or reconfigures the VM. A process that is already in a job (wsmd's child job)
// gets a nested job; if Windows refuses, the priority and EcoQoS still apply and `cpu_cap_ok()` says false.
#include "wsm/host_resources.hpp"

#include <windows.h>
#include <string>

namespace wsm::runtime::hostres {

class ProcessLimiter {
public:
    ~ProcessLimiter() { reset(); }

    // Attach to `pid` (0 detaches) and apply the plan. Returns false when nothing could be applied.
    bool apply(DWORD pid, const Plan& plan, int vcpus) {
        if (pid != pid_) { reset(); if (pid) attach(pid); }
        if (!proc_) return false;
        bool any = false;
        // CPU cap
        if (job_) {
            JOBOBJECT_CPU_RATE_CONTROL_INFORMATION ci{};
            const uint32_t rate = job_cpu_rate(plan.cap_pct_of_vcpus, vcpus, host_logical());
            if (rate) { ci.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP; ci.CpuRate = rate; }
            else      { ci.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP; ci.CpuRate = 10000; }   // 100 % = no cap
            if (SetInformationJobObject(job_, JobObjectCpuRateControlInformation, &ci, sizeof(ci))) { cap_ok_ = true; applied_rate_ = rate; any = true; }
            else cap_ok_ = false;
        }
        const DWORD cls = plan.priority == Priority::Idle ? IDLE_PRIORITY_CLASS : plan.priority == Priority::BelowNormal ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
        if (SetPriorityClass(proc_, cls)) any = true;
        PROCESS_POWER_THROTTLING_STATE st{}; st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = plan.eco_qos ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
        st.StateMask = st.ControlMask;
        if (SetProcessInformation(proc_, ProcessPowerThrottling, &st, sizeof(st))) any = true;
        return any;
    }
    bool attached() const { return proc_ != nullptr; }
    bool cpu_cap_ok() const { return cap_ok_; }
    uint32_t applied_rate() const { return applied_rate_; }   // job rate units (1/100 %), 0 = none

    // CPU used since the previous call, in cores (1.0 = one logical processor busy). 0 on the first call.
    double cpu_cores() {
        if (!proc_) return 0;
        FILETIME c, e, k, u;
        if (!GetProcessTimes(proc_, &c, &e, &k, &u)) return 0;
        auto v = [](FILETIME f) { return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        const unsigned long long cpu = v(k) + v(u);
        const unsigned long long now = GetTickCount64();
        double r = 0;
        if (last_tick_ && now > last_tick_) r = static_cast<double>(cpu - last_cpu_) / 1e4 / static_cast<double>(now - last_tick_);   // 100 ns units -> ms
        last_cpu_ = cpu; last_tick_ = now;
        return r < 0 ? 0 : r;
    }
    static int host_logical() { SYSTEM_INFO si; GetSystemInfo(&si); return static_cast<int>(si.dwNumberOfProcessors); }

private:
    void attach(DWORD pid) {
        pid_ = pid;
        proc_ = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc_) return;
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_ && !AssignProcessToJobObject(job_, proc_)) { CloseHandle(job_); job_ = nullptr; }   // refused: priority/EcoQoS only
    }
    void reset() {
        if (job_) { CloseHandle(job_); job_ = nullptr; }      // the limits stay with the process; no kill-on-close
        if (proc_) { CloseHandle(proc_); proc_ = nullptr; }
        pid_ = 0; cap_ok_ = false; applied_rate_ = 0; last_cpu_ = 0; last_tick_ = 0;
    }
    DWORD pid_ = 0;
    HANDLE proc_ = nullptr, job_ = nullptr;
    bool cap_ok_ = false;
    uint32_t applied_rate_ = 0;
    unsigned long long last_cpu_ = 0, last_tick_ = 0;
};

} // namespace wsm::runtime::hostres
