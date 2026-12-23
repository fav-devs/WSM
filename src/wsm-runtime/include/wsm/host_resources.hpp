#pragma once
// "Host resource usage" (Settings > Performance): how much of the PC the macOS runtime (QEMU) may take.
// Pure policy here (tested); host_governor.hpp applies it with a job-object CPU cap, the process priority class
// and EcoQoS, live, without restarting the VM.
#include <algorithm>
#include <cstdint>
#include <string>

namespace wsm::runtime::hostres {

enum class Mode { Balanced, Low, Unlimited };
enum class Priority { Normal, BelowNormal, Idle };

inline const char* mode_name(Mode m) { return m == Mode::Low ? "low" : m == Mode::Unlimited ? "unlimited" : "balanced"; }
inline bool parse_mode(std::string s, Mode& out) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '"')) s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '"')) s.erase(s.begin());
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "balanced") out = Mode::Balanced; else if (s == "low") out = Mode::Low; else if (s == "unlimited") out = Mode::Unlimited; else return false;
    return true;
}

struct Plan {
    int cap_pct_of_vcpus = 0;      // 0 = no CPU cap; else the share of the VM's own vCPUs it may use (1..100)
    Priority priority = Priority::Normal;
    bool eco_qos = false;          // Windows' efficiency mode (EcoQoS) for the process
    bool operator==(const Plan& o) const { return cap_pct_of_vcpus == o.cap_pct_of_vcpus && priority == o.priority && eco_qos == o.eco_qos; }
};

// `background` = no Mac window is focused and the VM is idle.
inline Plan plan_for(Mode m, bool background) {
    switch (m) {
    case Mode::Unlimited: return {0, Priority::Normal, false};
    // No hard cap in any mode: measured on this stack, a job hard cap below what the guest wants does not slow macOS down, it
    // stalls it (5 vCPU threads spend the budget at once and freeze together: 0.1 core, SSH round trips of 14 s, window
    // reporter timeouts). Low had one (50 %, 25 % in the background, idle priority): a start took over 5 minutes, macOS
    // stopped answering for minutes at load 150, and the cap stayed on QEMU when wsmd ended. EcoQoS + below-normal
    // priority give the PC's own apps first call without that risk; Low does so while a Mac window is in use too.
    case Mode::Balanced:  return background ? Plan{0, Priority::BelowNormal, true} : Plan{0, Priority::Normal, false};
    case Mode::Low:       return background ? Plan{0, Priority::BelowNormal, true} : Plan{0, Priority::BelowNormal, false};
    }
    return {};
}

// macOS starts at full speed: held back, it takes minutes to reach the desktop and misses WSM's own deadlines.
// Over kSettleMs after the window reporter first answered (logging in is still heavy then), or after kGiveUpMs
// without a desktop. since_* = time since then, -1 = not yet.
class Startup {
public:
    static constexpr int64_t kSettleMs = 120 * 1000, kGiveUpMs = 30 * 60 * 1000;
    void reset() { started_ = desktop_ = -1; }
    bool starting(int64_t now_ms, bool desktop) {
        if (started_ < 0) started_ = now_ms;
        if (desktop && desktop_ < 0) desktop_ = now_ms;
        return desktop_ >= 0 ? now_ms - desktop_ < kSettleMs : now_ms - started_ < kGiveUpMs;
    }
private:
    int64_t started_ = -1, desktop_ = -1;
};

// Job objects measure the cap against ALL host logical processors, in 1/100 of a percent (1..10000).
inline uint32_t job_cpu_rate(int cap_pct_of_vcpus, int vcpus, int host_logical) {
    if (cap_pct_of_vcpus <= 0) return 0;
    vcpus = std::max(1, vcpus); host_logical = std::max(1, host_logical);
    const double share = std::min(1.0, static_cast<double>(std::min(vcpus, host_logical)) / host_logical);   // vCPUs can't use more than all cores
    const double rate = share * std::min(100, cap_pct_of_vcpus) * 100.0;
    return static_cast<uint32_t>(std::clamp(rate, 1.0, 10000.0));
}

// Decides when the VM is "in the background": nobody looks at a Mac window and the VM is quiet.
// Enter after `enter_ticks` consecutive quiet, unfocused ticks; leave at once when a Mac window is focused or the
// VM wants more than 90 % of what the background cap gives it (something real is running: a build, a download).
class Governor {
public:
    explicit Governor(int enter_ticks = 5) : enter_ticks_(enter_ticks) {}
    // usage_cores = the VM's CPU use in cores (1.0 = one logical processor fully busy); cap_cores = the background cap in cores (0 = none).
    //
    // input_quiet_ms = time since the user last typed or clicked into a Mac window (-1 = unknown). macOS never drops below
    // ~2.3 cores on this stack even when nobody uses it, so "quiet CPU" alone never became true and the cap never applied:
    // 90 s without input and no focused Mac window is background by itself, and it ends only on focus or input (the VM's
    // own load can't tell idle from busy there, because the cap itself makes it look busy).
    static constexpr int64_t kQuietInputMs = 90 * 1000;
    bool tick(bool mac_window_focused, double usage_cores, double bg_cap_cores, int64_t input_quiet_ms = -1) {
        if (mac_window_focused) { background_ = false; by_input_ = false; quiet_ = 0; return false; }
        if (input_quiet_ms >= kQuietInputMs) { background_ = true; by_input_ = true; return true; }
        if (by_input_) { background_ = false; by_input_ = false; quiet_ = 0; }                 // input again: back to full speed
        if (background_) {
            if (bg_cap_cores > 0 && usage_cores >= 0.9 * bg_cap_cores) { background_ = false; quiet_ = 0; }
            return background_;
        }
        quiet_ = usage_cores < 0.4 ? quiet_ + 1 : 0;
        if (quiet_ >= enter_ticks_) background_ = true;
        return background_;
    }
    bool background() const { return background_; }
private:
    int enter_ticks_, quiet_ = 0;
    bool background_ = false, by_input_ = false;
};

} // namespace wsm::runtime::hostres
