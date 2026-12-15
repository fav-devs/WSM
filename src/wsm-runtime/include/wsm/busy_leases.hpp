#pragma once
// Keep-awake leases (docs/wsm-build.md): a client doing long work in macOS that WSM cannot see (a build over ssh, a long
// `wsm exec`) holds a lease, and wsmd's idle rule does not pause the runtime while one is live. A lease has a time to
// live and is renewed by its holder: a client that dies stops renewing and its lease runs out by itself, so a crashed
// `wsm build` can never keep the Mac awake for good. Header only, no OS calls (tests/wsm_busy_leases_tests.cpp).
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace wsm::runtime {

struct BusyLease {
    std::string id, reason;
    int64_t since_ms = 0, until_ms = 0;
};

class BusyLeases {
public:
    static constexpr int64_t kMaxTtlMs = 30 * 60 * 1000;   // one renewal keeps the Mac awake at most this long
    static constexpr size_t kMaxLeases = 32;

    // Letters, digits, '.', '_' and '-', 1-64 of them: ids end up in JSON and logs.
    static bool id_ok(const std::string& id) {
        if (id.empty() || id.size() > 64) return false;
        for (unsigned char c : id)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
        return true;
    }

    // Takes or renews lease `id` for ttl_ms from now (clamped to 1 s .. kMaxTtlMs); ttl_ms <= 0 releases it.
    // False: a bad id, or no room for a new lease.
    bool renew(const std::string& id, const std::string& reason, int64_t ttl_ms, int64_t now_ms) {
        if (!id_ok(id)) return false;
        std::lock_guard<std::mutex> l(mu_);
        prune(now_ms);
        auto it = std::find_if(leases_.begin(), leases_.end(), [&](const BusyLease& b) { return b.id == id; });
        if (ttl_ms <= 0) {
            if (it != leases_.end()) leases_.erase(it);
            return true;
        }
        ttl_ms = std::clamp<int64_t>(ttl_ms, 1000, kMaxTtlMs);
        if (it == leases_.end()) {
            if (leases_.size() >= kMaxLeases) return false;
            leases_.push_back(BusyLease{id, {}, now_ms, 0});
            it = leases_.end() - 1;
        }
        it->reason = clean(reason);
        it->until_ms = now_ms + ttl_ms;
        return true;
    }

    bool active(int64_t now_ms) {
        std::lock_guard<std::mutex> l(mu_);
        prune(now_ms);
        return !leases_.empty();
    }

    std::vector<BusyLease> list(int64_t now_ms) {
        std::lock_guard<std::mutex> l(mu_);
        prune(now_ms);
        return leases_;
    }

    // GET /api/vm/busy: {"busy":true,"leases":[{"id":"build-42","reason":"wsm build notes","age_s":61,"expires_in_s":59}]}
    std::string json(int64_t now_ms) {
        const auto all = list(now_ms);
        std::string o = std::string("{\"busy\":") + (all.empty() ? "false" : "true") + ",\"leases\":[";
        for (size_t i = 0; i < all.size(); ++i) {
            if (i) o += ",";
            o += "{\"id\":\"" + all[i].id + "\",\"reason\":\"" + all[i].reason + "\",\"age_s\":" +
                 std::to_string((now_ms - all[i].since_ms) / 1000) + ",\"expires_in_s\":" +
                 std::to_string((all[i].until_ms - now_ms + 999) / 1000) + "}";
        }
        return o + "]}";
    }

private:
    void prune(int64_t now_ms) {
        leases_.erase(std::remove_if(leases_.begin(), leases_.end(), [&](const BusyLease& b) { return b.until_ms <= now_ms; }),
                      leases_.end());
    }
    // Printable ASCII without quotes or backslashes, at most 120 characters: safe in JSON as is.
    static std::string clean(const std::string& s) {
        std::string o;
        for (unsigned char c : s) {
            if (o.size() >= 120) break;
            o.push_back(c >= 0x20 && c < 0x7f && c != '"' && c != '\\' ? static_cast<char>(c) : '?');
        }
        return o;
    }
    std::mutex mu_;
    std::vector<BusyLease> leases_;
};

}  // namespace wsm::runtime
