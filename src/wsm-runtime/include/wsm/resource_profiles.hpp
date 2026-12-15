#pragma once
// Resource profiles (docs/resource-profiles.md): optional "lean" and "desktop" CPU/memory sizes for the
// runtime. macOS has no CPU hot-unplug and no memory balloon, so a size only changes at a restart.
// Pure code (no OS dependencies) so it is unit tested by wsm_resource_profiles_tests.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace wsm::runtime::profiles {

struct Size {
    int cpus = 0;
    int memory_mib = 0;
    bool operator==(const Size& o) const { return cpus == o.cpus && memory_mib == o.memory_mib; }
    bool operator!=(const Size& o) const { return !(*this == o); }
};

struct Config {
    bool enabled = false;
    Size lean{3, 6144};
    Size desktop{5, 10240};
    bool has_original = false;      // the user's own vm.toml values, kept while profiles manage the file
    Size original{};
};

struct Limits {
    int min_cpus = 2, max_cpus = 2;
    int min_mib = 4096, max_mib = 4096;
};

// Never below 2 CPUs / 4096 MiB, never above host RAM / 2 or (logical cores - 1). Memory in 256 MiB steps.
inline Limits host_limits(uint64_t host_ram_mib, int host_logical_cores) {
    Limits l;
    l.max_cpus = std::max(l.min_cpus, host_logical_cores - 1);
    l.max_mib = std::max<int>(l.min_mib, static_cast<int>(std::min<uint64_t>(host_ram_mib / 2, 1u << 20) / 256 * 256));
    return l;
}

inline Size clamp(Size s, const Limits& l) {
    s.cpus = std::clamp(s.cpus, l.min_cpus, l.max_cpus);
    s.memory_mib = std::clamp(s.memory_mib / 256 * 256, l.min_mib, l.max_mib);
    return s;
}

inline bool at_least(const Size& have, const Size& want) { return have.cpus >= want.cpus && have.memory_mib >= want.memory_mib; }

// "lean" / "desktop" when `actual` is that profile's size, else "custom".
inline const char* identify(const Size& actual, const Config& c) {
    if (actual == c.desktop) return "desktop";
    if (actual == c.lean) return "lean";
    return "custom";
}

// The size the next cold start must use, or false to leave vm.toml alone.
// enabled: the lean size (or the desktop size when Desktop mode was requested); disabled with a saved
// original: that original comes back once. `current` is what vm.toml holds now.
inline bool size_for_start(const Config& c, bool desktop_requested, const Size& current, Size& out) {
    if (c.enabled) { out = desktop_requested ? c.desktop : c.lean; return out != current; }
    if (c.has_original) { out = c.original; return out != current; }
    return false;
}

// ---- JSON (flat, tolerant) -------------------------------------------------------------------------
namespace detail {
inline std::string section(const std::string& j, const std::string& key) {      // the {...} after "key":
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return {};
    k = j.find('{', k + needle.size());
    if (k == std::string::npos) return {};
    const size_t e = j.find('}', k);
    return e == std::string::npos ? std::string() : j.substr(k, e - k + 1);
}
inline bool number(const std::string& j, const std::string& key, int& out) {
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return false;
    k = j.find(':', k + needle.size());
    if (k == std::string::npos) return false;
    ++k;
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    char* end = nullptr;
    const long v = std::strtol(j.c_str() + k, &end, 10);
    if (end == j.c_str() + k) return false;
    out = static_cast<int>(v);
    return true;
}
inline bool boolean(const std::string& j, const std::string& key, bool& out) {
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return false;
    k = j.find(':', k + needle.size());
    if (k == std::string::npos) return false;
    ++k;
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    if (j.compare(k, 4, "true") == 0) { out = true; return true; }
    if (j.compare(k, 5, "false") == 0) { out = false; return true; }
    return false;
}
inline void size_from(const std::string& j, const std::string& key, Size& s) {
    const std::string sec = section(j, key);
    int v = 0;
    if (sec.empty()) return;
    if (number(sec, "cpus", v)) s.cpus = v;
    if (number(sec, "memory_mib", v)) s.memory_mib = v;
}
} // namespace detail

// Merges `json` into `c`: only the fields present change (a POST may send just {"enabled":true}).
// Returns false when a present value has the wrong type.
inline bool merge_json(const std::string& json, Config& c, std::string& err) {
    if (json.find('{') == std::string::npos) { err = "body must be a JSON object"; return false; }
    bool b = false;
    if (json.find("\"enabled\"") != std::string::npos) {
        if (!detail::boolean(json, "enabled", b)) { err = "enabled must be true or false"; return false; }
        c.enabled = b;
    }
    detail::size_from(json, "lean", c.lean);
    detail::size_from(json, "desktop", c.desktop);
    const std::string orig = detail::section(json, "original");
    if (!orig.empty()) { c.has_original = true; detail::size_from(json, "original", c.original); }
    return true;
}

inline std::string size_json(const Size& s) {
    return "{\"cpus\":" + std::to_string(s.cpus) + ",\"memory_mib\":" + std::to_string(s.memory_mib) + "}";
}
inline std::string config_json(const Config& c) {
    return std::string("{\"enabled\":") + (c.enabled ? "true" : "false") + ",\"lean\":" + size_json(c.lean) +
           ",\"desktop\":" + size_json(c.desktop) + (c.has_original ? ",\"original\":" + size_json(c.original) : std::string()) + "}";
}

// "6 GB, 3 CPUs" for dialogs.
inline std::string describe(const Size& s) {
    const double gb = s.memory_mib / 1024.0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), s.memory_mib % 1024 ? "%.1f GB, %d CPUs" : "%.0f GB, %d CPUs", gb, s.cpus);
    return buf;
}

} // namespace wsm::runtime::profiles
