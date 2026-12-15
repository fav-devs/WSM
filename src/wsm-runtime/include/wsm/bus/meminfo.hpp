#pragma once
// meminfo.hpp - the Windows side of adaptive memory (docs/adaptive-memory.md). Pure C++20, no Windows API, so the tests
// run on Linux; DeviceHost calls it once a second while the bus section is open.
//
//   read_guest   the Mac's report (wsm-memd, through WsmBus.kext) from the bus header: what macOS uses, may use, gave back
//   write_host   the PC's side: its free memory, the user's limit, "the PC is low", "adaptive memory off"
//   state_json   both, for GET /api/settings/memory and /api/vm/status
//   ReleaseCheck the host-side proof: did QEMU's working set / the PC's available RAM move by what the Mac gave back?
// Settings: runtime\config\memory.json {"adaptive": true, "limit_mib": 0, "release": "auto"[, "off_reason": "..."]}.
// "release" is the balloon= mode wsmd writes into vm.toml's wsm-bus-pci arguments (applies at the next start of macOS):
//   auto        the default: trim-reset when guest RAM is a shared section (share=on, WSM's layout), else discard
//   off         nothing is freed on Windows
//   trim        QEMU takes the balloon's pages out of its working set (VirtualUnlock); safe on the shared section
//   trim-reset  MEM_RESET on the view first, so Windows need not write the pages out (measured on the real Mac)
// "off_reason": wsmd set release to off by itself (release_guard: the bus never opened, QEMU reported a balloon error).
// While it is set the host block says OFF, so wsm-memd gives macOS everything back at once; setting release or adaptive
// again clears it.
// Both halves must be on for Windows to get RAM back: this, and `wsmg memory enable` in the Mac.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../mini_json.hpp"
#include "wsm_bus_proto.h"

namespace wsm::bus::mem {

struct Settings {
    bool adaptive = true;      // false: the host block says OFF, wsm-memd gives macOS everything back
    uint32_t limit_mib = 0;    // cap on what macOS may use (it still gets what it needs + a quarter headroom), 0 = none
    std::string release = "auto";  // wsm-bus-pci balloon=: auto | off | trim | trim-reset (see above)
    std::string off_reason;        // why wsmd turned release off by itself ("" = it did not)
};

inline bool valid_release(const std::string& r) { return r == "auto" || r == "off" || r == "trim" || r == "trim-reset"; }

// Is guest RAM a shared section? WSM's layout is (reims-ctl's memory backend, share=on); only an explicit share=off
// (or a private memory backend) in vm.toml says otherwise.
inline bool ram_is_shared(const std::string& vm_toml) {
    return vm_toml.find("share=off") == std::string::npos && vm_toml.find("share=false") == std::string::npos;
}

// The balloon= wsm-bus-pci gets for `release`: "auto" becomes trim-reset on a shared section and discard on private RAM
// (where the device would turn a private-RAM mode into trim anyway, and trim-reset is what the real Mac measured).
inline std::string resolve_release(const std::string& release, bool shared_ram) {
    if (release == "auto") return shared_ram ? "trim-reset" : "discard";
    return release;
}

// wsm-bus-pci's balloon= value as enum wsmbus_bal_mode, -1 if unknown (and back).
inline int release_mode(const std::string& r) {
    if (r == "off") return WSMBUS_BAL_MODE_OFF;
    if (r == "discard") return WSMBUS_BAL_MODE_DISCARD;
    if (r == "reset") return WSMBUS_BAL_MODE_RESET;
    if (r == "decommit") return WSMBUS_BAL_MODE_DECOMMIT;
    if (r == "trim") return WSMBUS_BAL_MODE_TRIM;
    if (r == "trim-reset") return WSMBUS_BAL_MODE_TRIM_RESET;
    return -1;
}
inline std::string release_name(int mode) {
    static const char* const names[] = {"off", "discard", "reset", "decommit", "trim", "trim-reset"};
    return mode >= 0 && mode < 6 ? names[mode] : "";
}

inline std::string settings_json(const Settings& s) {
    return std::string("{\"adaptive\":") + (s.adaptive ? "true" : "false") + ",\"limit_mib\":" + std::to_string(s.limit_mib) +
           ",\"release\":" + runtime::mj::quote(s.release) +
           (s.off_reason.empty() ? std::string() : ",\"off_reason\":" + runtime::mj::quote(s.off_reason)) + "}";
}

// Applies the keys present in `json` to `s`. Returns "" or what is wrong (then `s` is unchanged).
inline std::string merge_settings(Settings& s, const std::string& json) {
    runtime::mj::Value v;
    if (!runtime::mj::parse(json, v) || !v.is_obj()) return "expected a JSON object";
    Settings n = s;
    bool user_choice = false, reason_given = false;
    for (const auto& [k, val] : v.o) {
        if (k == "adaptive") {
            if (val.t != runtime::mj::Value::T::Bool) return "adaptive must be true or false";
            n.adaptive = val.b;
        } else if (k == "limit_mib") {
            if (val.t != runtime::mj::Value::T::Num || val.n < 0 || val.n > 4194304 || val.n != static_cast<double>(static_cast<uint32_t>(val.n)))
                return "limit_mib must be a whole number of MiB (0 = no limit)";
            n.limit_mib = static_cast<uint32_t>(val.n);
            if (n.limit_mib && n.limit_mib < 2048) return "limit_mib below 2048 is not allowed (macOS needs at least 2 GB)";
        } else if (k == "release") {
            if (!val.is_str() || !valid_release(val.s)) return "release must be auto, off, trim or trim-reset";
            n.release = val.s;
            user_choice = true;
        } else if (k == "off_reason") {   // memory.json only: what wsmd itself wrote
            if (!val.is_str() || val.s.size() > 200) return "off_reason must be a short string";
            n.off_reason = val.s;
            reason_given = true;
        } else {
            return "unknown key: " + k;
        }
        if (k == "adaptive") user_choice = true;
    }
    if (user_choice && !reason_given) n.off_reason.clear();   // the user chose again: wsmd's own "off" is over
    s = n;
    return "";
}

namespace detail {
template <class T> inline T ld(const volatile T& v) { return std::atomic_ref<T>(const_cast<T&>(v)).load(std::memory_order_acquire); }
template <class T> inline void st(volatile T& v, T x) { std::atomic_ref<T>(const_cast<T&>(v)).store(x, std::memory_order_release); }
}

inline volatile wsmbus_mem_guest* guest_block(uint8_t* shm) {
    return reinterpret_cast<volatile wsmbus_mem_guest*>(shm + WSMBUS_MEMINFO_OFF);
}
inline volatile wsmbus_mem_host* host_block(uint8_t* shm) {
    return reinterpret_cast<volatile wsmbus_mem_host*>(shm + WSMBUS_MEMINFO_OFF + sizeof(wsmbus_mem_guest));
}

// Seqlock read of the guest block. False when there is none (no wsm-memd, older kext) or it kept changing.
inline bool read_guest(uint8_t* shm, wsmbus_mem_guest& out) {
    volatile wsmbus_mem_guest* g = guest_block(shm);
    for (int tries = 0; tries < 16; tries++) {
        uint32_t s1 = detail::ld(g->seq);
        if (s1 & 1) continue;
        std::atomic_thread_fence(std::memory_order_acquire);
        std::memcpy(&out, const_cast<const wsmbus_mem_guest*>(g), sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (detail::ld(g->seq) != s1) continue;
        if (out.magic != WSMBUS_MEM_GUEST_MAGIC) return false;
        out.reason[sizeof(out.reason) - 1] = 0;   // the guest is not trusted to terminate it
        return true;
    }
    return false;
}

// Seqlock write of the host block (magic and seq are set here).
inline void write_host(uint8_t* shm, const wsmbus_mem_host& in) {
    volatile wsmbus_mem_host* h = host_block(shm);
    uint32_t seq = detail::ld(h->seq) & ~1u;
    detail::st(h->seq, seq + 1);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    wsmbus_mem_host tmp = in;
    tmp.magic = WSMBUS_MEM_HOST_MAGIC;
    tmp.seq = seq + 1;
    std::memcpy(const_cast<wsmbus_mem_host*>(h), &tmp, sizeof(tmp));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    detail::st(h->seq, seq + 2);
}

// Whose QEMU the release check reads: this VM's; when it is not running, the one other VM under vms\ that runs (a
// clone started for a test); none when several do (which one macOS reports from is not known then).
inline uint32_t choose_qemu_pid(uint32_t own, const std::vector<uint32_t>& others_running) {
    if (own) return own;
    return others_running.size() == 1 ? others_running[0] : 0;
}

// wsmd remembers the balloon= it started QEMU with in a small file (qemu_args() writes it). After a wsmd restart while the
// VM keeps running that file is the only record of it; it counts when it is a known mode and was written before this
// QEMU process was created (so it is the file of this QEMU's start, not of a later one or of an older QEMU).
inline std::string recover_started_release(const std::string& file_text, uint64_t file_mtime_ms, uint64_t qemu_start_ms) {
    std::string r;
    for (char c : file_text) {
        if (c == '\r' || c == '\n' || c == ' ') { if (!r.empty()) break; continue; }
        r += c;
    }
    if (release_mode(r) < 0 || file_mtime_ms > qemu_start_ms) return "";
    return r;
}

// The PC is short of memory: less than 1.5 GB, or less than a tenth of its RAM, available.
inline bool host_low(uint64_t total_mib, uint64_t avail_mib) {
    uint64_t need = total_mib / 10;
    if (need < 1536) need = 1536;
    return avail_mib < need;
}

// `started`: the balloon= this VM's QEMU was started with ("" = not known): what macOS sees until its next start.
inline wsmbus_mem_host make_host(const Settings& s, uint64_t total_mib, uint64_t avail_mib, uint64_t qemu_ws_mib, uint64_t now_ns,
                                 const std::string& started = "") {
    wsmbus_mem_host h{};
    const int mode = release_mode(started);
    h.bal_mode = mode >= 0 ? static_cast<uint32_t>(mode) + 1 : 0;
    h.flags = (s.adaptive && s.off_reason.empty() ? 0u : WSMBUS_MEMF_HOST_OFF) | (host_low(total_mib, avail_mib) ? WSMBUS_MEMF_HOST_LOW : 0u);
    h.limit_mib = s.limit_mib;
    h.host_total_mib = static_cast<uint32_t>(total_mib);
    h.host_avail_mib = static_cast<uint32_t>(avail_mib);
    h.qemu_ws_mib = static_cast<uint32_t>(qemu_ws_mib);
    h.update_ns = now_ns;
    return h;
}

// The release guard: when to turn release off by itself (docs/adaptive-memory.md, "Self-protection"). wsmd feeds it every
// few seconds; a non-empty answer is the reason it writes into memory.json (release = off, off_reason).
struct GuardInput {
    std::string started_release;   // balloon= the last QEMU was started with ("" = no wsm-bus-pci, "off": nothing to guard)
    std::string new_log;           // QEMU's log text written since the last look
    bool qemu_running = false;
    bool bus_ever_open = false;    // since this QEMU started
    uint64_t running_ms = 0;       // how long this QEMU has run
};
constexpr uint64_t kBusNeverOpenMs = 5 * 60 * 1000;

inline std::string release_guard(const GuardInput& in, uint64_t never_open_ms = kBusNeverOpenMs) {
    if (in.started_release.empty() || in.started_release == "off") return "";
    if (in.new_log.find("wsm-bus-pci: cannot give the guest its RAM back") != std::string::npos)
        return "QEMU could not give macOS its RAM back (Windows is out of commit)";
    if (in.new_log.find("wsm-bus-pci: balloon=") != std::string::npos)   // refused: QEMU did not start
        return "QEMU refused balloon=" + in.started_release + " (an older QEMU?)";
    if (in.qemu_running && !in.bus_ever_open && in.running_ms >= never_open_ms)
        return "the WSM bus did not open in " + std::to_string(never_open_ms / 60000) + " minutes";
    return "";
}

// Notices a report that stopped changing (wsm-memd stopped, macOS paused or hung).
class Freshness {
public:
    // Returns the age in ms of the guest's last update, given this read and the host clock.
    uint64_t age_ms(const wsmbus_mem_guest& g, uint64_t now_ms) {
        if (!seen_ || g.update_ns != last_update_ns_) {
            seen_ = true;
            last_update_ns_ = g.update_ns;
            changed_at_ms_ = now_ms;
        }
        return now_ms - changed_at_ms_;
    }
    void reset() { seen_ = false; }

private:
    bool seen_ = false;
    uint64_t last_update_ns_ = 0, changed_at_ms_ = 0;
};

// What Windows sees, once a second, for the host-side proof that releasing works (QEMU's process and the PC).
struct HostSample {
    uint64_t t_ms = 0;
    uint64_t released_mib = 0;      // the Mac's report: pages QEMU says it released (BAL_PAGES)
    uint64_t qemu_ws_mib = 0;       // QEMU's working set (the section's pages count while resident)
    uint64_t qemu_private_mib = 0;  // QEMU's private bytes (the section's commit is not in it)
    uint64_t pc_avail_mib = 0;      // the PC's available RAM (standby + free + zero lists)
    uint64_t pc_commit_mib = 0;     // the PC's commit charge
};

// Compares the newest sample with the baseline: the first one, taken again whenever the amount given back falls (a
// deflate, or a VM restart, where the count starts at 0), so only growth since then is judged. Verdicts (QEMU's working-set drop / what the Mac gave back):
//   idle       less than 128 MiB given back since the baseline: nothing to judge
//   measuring  the amount changed in the last 5 s (trim is immediate; Windows' own lists settle within seconds)
//   returned   >= 50%   partly  >= 10%   kept  < 10% (e.g. balloon=off, or another view keeps the pages resident)
// The working set moves with everything the guest does, so the verdict is evidence, not an exact account; the PC's
// available RAM and commit are shown beside it (commit stays put with trim: the section keeps its charge).
class ReleaseCheck {
public:
    void add(const HostSample& s) {
        if (!have_ || s.released_mib < last_.released_mib || s.released_mib <= base_.released_mib) {
            base_ = s;
            changed_at_ms_ = s.t_ms;
        } else if (s.released_mib != last_.released_mib) {
            changed_at_ms_ = s.t_ms;
        }
        have_ = true;
        last_ = s;
    }
    void reset() { have_ = false; }

    std::string verdict() const {
        if (!have_) return "idle";
        const uint64_t given = last_.released_mib - base_.released_mib;
        if (given < 128) return "idle";
        if (last_.t_ms - changed_at_ms_ < 5000) return "measuring";
        const int64_t pct = ratio_pct();
        return pct >= 50 ? "returned" : pct >= 10 ? "partly" : "kept";
    }

    int64_t ratio_pct() const {
        const uint64_t given = have_ ? last_.released_mib - base_.released_mib : 0;
        if (!given) return 0;
        const int64_t drop = diff(base_.qemu_ws_mib, last_.qemu_ws_mib);
        return drop <= 0 ? 0 : drop * 100 / static_cast<int64_t>(given);
    }

    std::string json() const {
        std::string o = "{\"verdict\":" + runtime::mj::quote(verdict());
        if (have_) {
            auto num = [&](const char* k, int64_t v) { o += std::string(",\"") + k + "\":" + std::to_string(v); };
            num("given_mib", static_cast<int64_t>(last_.released_mib - base_.released_mib));
            num("qemu_ws_drop_mib", diff(base_.qemu_ws_mib, last_.qemu_ws_mib));
            num("qemu_private_drop_mib", diff(base_.qemu_private_mib, last_.qemu_private_mib));
            num("pc_avail_gain_mib", diff(last_.pc_avail_mib, base_.pc_avail_mib));
            num("pc_commit_drop_mib", diff(base_.pc_commit_mib, last_.pc_commit_mib));
            num("ratio_pct", ratio_pct());
            num("qemu_ws_mib", static_cast<int64_t>(last_.qemu_ws_mib));
            num("baseline_age_s", static_cast<int64_t>((last_.t_ms - base_.t_ms) / 1000));
        }
        return o + "}";
    }

private:
    static int64_t diff(uint64_t a, uint64_t b) { return static_cast<int64_t>(a) - static_cast<int64_t>(b); }
    bool have_ = false;
    HostSample base_, last_;
    uint64_t changed_at_ms_ = 0;
};

// When the Mac stops reporting (wsm-memd or all of macOS starved: on the real Mac this happened while Windows' CPU was
// busy), the balloon cannot move, and QEMU's working set would stay wherever it was, often at a peak. StaleTrim lets
// Windows trim QEMU's working set instead, conservatively, toward the last known use:
//   - only after kAfterMs without a fresh report, and only while adaptive memory was steering (the last fresh report
//     was ACTIVE);
//   - never below what macOS last used + its headroom + QEMU's own overhead (the working set above the allowance, at
//     least kMinOverheadMib), and only when the working set is more than kMarginMib above that;
//   - one step of at most kStepMib every kEveryMs.
// The trim is one-shot (wsmd lowers QEMU's working-set limit and puts it back at once): pages only leave the working
// set, nothing is lost, and macOS gets each one back on its next touch. A fresh report ends it.
struct StaleInput {
    uint64_t t_ms = 0;
    bool have_guest = false;
    uint64_t age_ms = 0;            // of the guest's report (Freshness)
    wsmbus_mem_guest g{};           // the report as it is now (the last one the Mac wrote)
    uint64_t qemu_ws_mib = 0;       // 0 = not known
};

class StaleTrim {
public:
    static constexpr uint64_t kAfterMs = 15000, kEveryMs = 5000, kStepMib = 1024, kMarginMib = 256, kMinOverheadMib = 512;

    // The working set to trim QEMU to now, in MiB; 0 = nothing to do.
    uint64_t step(const StaleInput& in) {
        if (!in.have_guest || !in.qemu_ws_mib) {
            reset();
            return 0;
        }
        if (in.age_ms <= 5000) {   // fresh: learn the use and QEMU's overhead; the balloon steers
            learned_ = (in.g.flags & WSMBUS_MEMF_ACTIVE) != 0;
            used_mib_ = in.g.used_mib;
            headroom_mib_ = in.g.headroom_mib;
            overhead_mib_ = in.qemu_ws_mib > in.g.allowance_mib ? in.qemu_ws_mib - in.g.allowance_mib : 0;
            if (overhead_mib_ < kMinOverheadMib) overhead_mib_ = kMinOverheadMib;
            stale_ = false;
            return 0;
        }
        if (in.age_ms < kAfterMs || !learned_) return 0;
        stale_ = true;
        const uint64_t floor = floor_mib();
        if (in.qemu_ws_mib <= floor + kMarginMib) return 0;
        if (trims_ && in.t_ms - last_trim_ms_ < kEveryMs) return 0;
        const uint64_t to = in.qemu_ws_mib - floor > kStepMib ? in.qemu_ws_mib - kStepMib : floor;
        last_trim_ms_ = in.t_ms;
        trims_++;
        last_from_mib_ = in.qemu_ws_mib;
        last_to_mib_ = to;
        return to;
    }
    // wsmd says whether Windows took it (false: no right to set QEMU's quota, say): no more tries until a fresh report.
    void applied(bool ok) {
        if (!ok) {
            learned_ = false;
            failed_++;
        }
    }
    void reset() {
        learned_ = stale_ = false;
    }
    uint64_t floor_mib() const { return used_mib_ + headroom_mib_ + overhead_mib_; }
    uint64_t trims() const { return trims_; }

    // {"stale":bool,"trims":n,"failed":n[,"floor_mib","last_from_mib","last_to_mib"]}
    std::string json() const {
        std::string o = std::string("{\"stale\":") + (stale_ ? "true" : "false");
        o += ",\"trims\":" + std::to_string(trims_) + ",\"failed\":" + std::to_string(failed_);
        if (learned_) o += ",\"floor_mib\":" + std::to_string(floor_mib());
        if (trims_) o += ",\"last_from_mib\":" + std::to_string(last_from_mib_) + ",\"last_to_mib\":" + std::to_string(last_to_mib_);
        return o + "}";
    }

private:
    bool learned_ = false, stale_ = false;
    uint64_t used_mib_ = 0, headroom_mib_ = 0, overhead_mib_ = 0;
    uint64_t last_trim_ms_ = 0, trims_ = 0, failed_ = 0, last_from_mib_ = 0, last_to_mib_ = 0;
};

inline std::string action_name(uint32_t a) { return a == 1 ? "grow" : a == 2 ? "shrink" : "hold"; }

// {"reported":bool, "stale":bool, "active":bool, "releases":bool, macOS numbers..., "pc_total_mib", "pc_avail_mib", "pc_low"}
inline std::string state_json(bool have_guest, const wsmbus_mem_guest& g, uint64_t age_ms, const wsmbus_mem_host& h,
                              const std::string& release = "", const std::string& verify_json = "",
                              const std::string& stale_trim_json = "") {
    std::string o = "{\"reported\":";
    o += have_guest ? "true" : "false";
    if (have_guest) {
        auto num = [&](const char* k, uint64_t v) { o += std::string(",\"") + k + "\":" + std::to_string(v); };
        o += std::string(",\"stale\":") + (age_ms > 5000 ? "true" : "false");
        o += std::string(",\"active\":") + ((g.flags & WSMBUS_MEMF_ACTIVE) ? "true" : "false");
        o += std::string(",\"releases\":") + ((g.flags & WSMBUS_MEMF_RELEASES) ? "true" : "false");
        num("total_mib", g.total_mib);
        num("used_mib", g.used_mib);
        num("allowance_mib", g.allowance_mib);
        num("target_mib", g.target_mib);
        num("balloon_mib", g.balloon_mib);
        num("released_mib", g.released_mib);
        num("cache_mib", g.cache_mib);
        num("compressed_mib", g.compressed_mib);
        num("headroom_mib", g.headroom_mib);
        num("hinted_mib", g.hinted_mib);
        num("pressure", g.pressure);
        num("grows", g.grows);
        num("shrinks", g.shrinks);
        num("age_ms", age_ms);
        o += ",\"action\":" + runtime::mj::quote(action_name(g.action));
        o += ",\"reason\":" + runtime::mj::quote(g.reason);
    }
    o += ",\"pc_total_mib\":" + std::to_string(h.host_total_mib) + ",\"pc_avail_mib\":" + std::to_string(h.host_avail_mib);
    o += std::string(",\"pc_low\":") + ((h.flags & WSMBUS_MEMF_HOST_LOW) ? "true" : "false");
    if (h.qemu_ws_mib) o += ",\"qemu_ws_mib\":" + std::to_string(h.qemu_ws_mib);
    if (!release.empty()) o += ",\"release\":" + runtime::mj::quote(release);
    if (h.bal_mode) o += ",\"started_release\":" + runtime::mj::quote(release_name(static_cast<int>(h.bal_mode) - 1));
    if (!verify_json.empty()) o += ",\"verify\":" + verify_json;
    if (!stale_trim_json.empty()) o += ",\"stale_trim\":" + stale_trim_json;
    return o + "}";
}

} // namespace wsm::bus::mem
