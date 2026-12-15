// bus_connect.hpp - how wsmd finds and keeps the host side of the WSM bus (docs/wsm-bus.md, docs/adaptive-memory.md).
// Pure (no Win32): DeviceHost's bus thread uses it on Windows; tests/bus/wsm_bus_connect_tests.cpp runs it on Linux.
//
// The bus is three named objects QEMU's wsm-bus-pci creates: Local\WSM.Bus.<name>.shm / .doorbell / .irq, <name> being the
// device's name= in the VM's arguments. wsmd opens them; until then `wsm memory status` and /api/vm/status say
// bus_open:false. What used to keep it that way for good on a working guest:
//   - the bus thread gave up after one failed attach, and a finished thread was never started again;
//   - it ran only when wsmd's own settings asked for the bus, not when the VM's arguments had the device;
//   - it always opened name "wsm-default", whatever name= the VM's arguments gave;
//   - Local\ is per Windows logon session: a QEMU started from another session (an SSH login, a scheduled task) has
//     its objects where wsmd's Local\ does not look.
// Now: the name comes from the running VM's vm.toml, the thread retries for ever (and reconnects when QEMU restarts),
// another session's namespace is tried when QEMU runs there, and the reason it is not open is reported.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../mini_json.hpp"

namespace wsm::bus::connect {

constexpr uint32_t kNoSession = 0xFFFFFFFFu;

// name= of the wsm-bus-pci device in a vm.toml or a QEMU command line; "" if there is no such device.
inline std::string device_name(const std::string& text) {
    for (std::size_t at = text.find("wsm-bus-pci"); at != std::string::npos; at = text.find("wsm-bus-pci", at + 1)) {
        std::size_t end = at;
        while (end < text.size() && text[end] != '"' && text[end] != '\'' && text[end] != ' ' && text[end] != '\t' &&
               text[end] != '\r' && text[end] != '\n')
            end++;
        const std::string arg = text.substr(at, end - at);   // wsm-bus-pci,name=wsm-default,balloon=trim-reset
        if (arg.size() > 11 && arg[11] != ',') continue;     // wsm-bus-pci-something: not the device
        for (std::size_t i = 0; i < arg.size();) {
            std::size_t j = arg.find(',', i);
            const std::string kv = arg.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (kv.rfind("name=", 0) == 0 && kv.size() > 5) return kv.substr(5);
            if (j == std::string::npos) break;
            i = j + 1;
        }
    }
    return "";
}

// Object-name prefixes to try, in order: our own session's Local\, then QEMU's session when it is another one.
inline std::vector<std::string> object_bases(const std::string& name, uint32_t own_session, uint32_t qemu_session) {
    std::vector<std::string> v{"Local\\WSM.Bus." + name + "."};
    if (qemu_session != kNoSession && own_session != kNoSession && qemu_session != own_session)
        v.push_back("Session\\" + std::to_string(qemu_session) + "\\WSM.Bus." + name + ".");
    return v;
}

// Should the bus thread run while macOS runs? When wsmd's settings use the bus, or the VM's arguments have the device.
inline bool thread_wanted(bool bus_needed, const std::string& release, bool device_in_args) {
    return bus_needed || (!release.empty() && release != "off") || device_in_args;
}

// Wait before the next try: 1 s for the first minute, then 5 s; 5 s after a failed attach (the memory is there but bad).
inline uint32_t retry_delay_ms(uint32_t tries, bool attach_failed) {
    if (attach_failed) return 5000;
    return tries < 60 ? 1000 : 5000;
}

enum class Phase { Idle, Opening, AttachFailed, Open };

struct State {
    Phase phase = Phase::Idle;
    std::string name;                 // the device name= in use
    std::string object;               // the last section name tried
    unsigned long error = 0;          // Win32 error of the last try
    uint32_t tries = 0;               // failed tries since the last connect
    uint32_t own_session = kNoSession, qemu_session = kNoSession;
    uint32_t qemu_pid = 0;
    bool name_from_args = false;      // false: the VM's arguments named no device, the default name was tried
};

// Why the bus is not open, in words ("" when it is).
inline std::string problem(const State& s) {
    switch (s.phase) {
        case Phase::Open: return "";
        case Phase::Idle: return "wsmd is not watching for the bus (macOS not running, or no bus device in its settings)";
        case Phase::AttachFailed: return "the bus memory " + s.object + " is there but too small or unreadable";
        case Phase::Opening: break;
    }
    const std::string obj = s.object.empty() ? "the bus" : s.object;
    if (s.error == 5)
        return obj + ": access denied (QEMU runs elevated or as another user and wsmd does not, or the other way round)";
    if (s.error == 2) {
        if (!s.qemu_pid) return obj + " not found: QEMU is not running";
        if (s.qemu_session != kNoSession && s.own_session != kNoSession && s.qemu_session != s.own_session)
            return obj + " not found: QEMU runs in Windows session " + std::to_string(s.qemu_session) + ", wsmd in session " +
                   std::to_string(s.own_session) + " (started over SSH or by a scheduled task?); start macOS from wsmd";
        return obj + " not found: QEMU has no wsm-bus-pci" + (s.name_from_args ? " under that name" : " (none in the VM's arguments)") +
               ", or an older QEMU";
    }
    return obj + ": Windows error " + std::to_string(s.error);
}

inline const char* phase_name(Phase p) {
    switch (p) {
        case Phase::Idle: return "idle";
        case Phase::Opening: return "opening";
        case Phase::AttachFailed: return "attach_failed";
        case Phase::Open: return "open";
    }
    return "idle";
}

// {"phase":...,"name":...,"object":...,"error":N,"tries":N,"wsmd_session":N,"qemu_session":N,"qemu_pid":N,"problem":...}
inline std::string state_json(const State& s) {
    auto sess = [](uint32_t v) { return v == kNoSession ? std::string("null") : std::to_string(v); };
    return std::string("{\"phase\":") + runtime::mj::quote(phase_name(s.phase)) + ",\"name\":" + runtime::mj::quote(s.name) +
           ",\"name_from_args\":" + (s.name_from_args ? "true" : "false") + ",\"object\":" + runtime::mj::quote(s.object) +
           ",\"error\":" + std::to_string(s.error) + ",\"tries\":" + std::to_string(s.tries) + ",\"wsmd_session\":" + sess(s.own_session) +
           ",\"qemu_session\":" + sess(s.qemu_session) + ",\"qemu_pid\":" + std::to_string(s.qemu_pid) +
           ",\"problem\":" + runtime::mj::quote(problem(s)) + "}";
}

} // namespace wsm::bus::connect
