#pragma once
// meminfo.hpp - the Windows side of adaptive memory (docs/adaptive-memory.md). Pure C++20, no Windows API, so the tests
// run on Linux; DeviceHost calls it once a second while the bus section is open.
//
//   read_guest   the Mac's report (wsm-memd, through WsmBus.kext) from the bus header: what macOS uses, may use, gave back
//   write_host   the PC's side: its free memory, the user's limit, "the PC is low", "adaptive memory off"
//   state_json   both, for GET /api/settings/memory and /api/vm/status
// Settings: runtime\config\memory.json {"adaptive": true, "limit_mib": 0}.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#include "../mini_json.hpp"
#include "wsm_bus_proto.h"

namespace wsm::bus::mem {

struct Settings {
    bool adaptive = true;      // false: the host block says OFF, wsm-memd gives macOS everything back
    uint32_t limit_mib = 0;    // cap on what macOS may use (it still gets what it needs + a quarter headroom), 0 = none
};

inline std::string settings_json(const Settings& s) {
    return std::string("{\"adaptive\":") + (s.adaptive ? "true" : "false") + ",\"limit_mib\":" + std::to_string(s.limit_mib) + "}";
}

// Applies the keys present in `json` to `s`. Returns "" or what is wrong (then `s` is unchanged).
inline std::string merge_settings(Settings& s, const std::string& json) {
    runtime::mj::Value v;
    if (!runtime::mj::parse(json, v) || !v.is_obj()) return "expected a JSON object";
    Settings n = s;
    for (const auto& [k, val] : v.o) {
        if (k == "adaptive") {
            if (val.t != runtime::mj::Value::T::Bool) return "adaptive must be true or false";
            n.adaptive = val.b;
        } else if (k == "limit_mib") {
            if (val.t != runtime::mj::Value::T::Num || val.n < 0 || val.n > 4194304 || val.n != static_cast<double>(static_cast<uint32_t>(val.n)))
                return "limit_mib must be a whole number of MiB (0 = no limit)";
            n.limit_mib = static_cast<uint32_t>(val.n);
            if (n.limit_mib && n.limit_mib < 2048) return "limit_mib below 2048 is not allowed (macOS needs at least 2 GB)";
        } else {
            return "unknown key: " + k;
        }
    }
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

// The PC is short of memory: less than 1.5 GB, or less than a tenth of its RAM, available.
inline bool host_low(uint64_t total_mib, uint64_t avail_mib) {
    uint64_t need = total_mib / 10;
    if (need < 1536) need = 1536;
    return avail_mib < need;
}

inline wsmbus_mem_host make_host(const Settings& s, uint64_t total_mib, uint64_t avail_mib, uint64_t qemu_ws_mib, uint64_t now_ns) {
    wsmbus_mem_host h{};
    h.flags = (s.adaptive ? 0u : WSMBUS_MEMF_HOST_OFF) | (host_low(total_mib, avail_mib) ? WSMBUS_MEMF_HOST_LOW : 0u);
    h.limit_mib = s.limit_mib;
    h.host_total_mib = static_cast<uint32_t>(total_mib);
    h.host_avail_mib = static_cast<uint32_t>(avail_mib);
    h.qemu_ws_mib = static_cast<uint32_t>(qemu_ws_mib);
    h.update_ns = now_ns;
    return h;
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

inline std::string action_name(uint32_t a) { return a == 1 ? "grow" : a == 2 ? "shrink" : "hold"; }

// {"reported":bool, "stale":bool, "active":bool, "releases":bool, macOS numbers..., "pc_total_mib", "pc_avail_mib", "pc_low"}
inline std::string state_json(bool have_guest, const wsmbus_mem_guest& g, uint64_t age_ms, const wsmbus_mem_host& h) {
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
        num("pressure", g.pressure);
        num("grows", g.grows);
        num("shrinks", g.shrinks);
        num("age_ms", age_ms);
        o += ",\"action\":" + runtime::mj::quote(action_name(g.action));
        o += ",\"reason\":" + runtime::mj::quote(g.reason);
    }
    o += ",\"pc_total_mib\":" + std::to_string(h.host_total_mib) + ",\"pc_avail_mib\":" + std::to_string(h.host_avail_mib);
    o += std::string(",\"pc_low\":") + ((h.flags & WSMBUS_MEMF_HOST_LOW) ? "true" : "false") + "}";
    return o;
}

} // namespace wsm::bus::mem
