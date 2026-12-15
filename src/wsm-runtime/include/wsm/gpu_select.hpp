#pragma once
// GPU selection for the Mac VM's virtual GPU (reims-vgpu). The vGPU picks its Vulkan device from
// the loader's order unless MESA_VK_DEVICE_SELECT names a "vendor:device" id (hex, as the
// Vulkan loader/Mesa read it). "Auto" means: leave the variable unset.
// Pure logic, header-only, tested in wsm_gpu_select_tests.
#include <cstdint>
#include <optional>
#include <string>

namespace wsm::runtime::gpu {

struct PciId { uint16_t vendor = 0, device = 0; };

inline int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// "1002:731f" / "10DE:2503" / " 0x1002:0x731F " -> ids. Exactly two 1..4 digit hex fields.
inline std::optional<PciId> parse_vendor_device(const std::string& in) {
    size_t b = in.find_first_not_of(" \t"), e = in.find_last_not_of(" \t");
    if (b == std::string::npos) return std::nullopt;
    std::string s = in.substr(b, e - b + 1);
    size_t colon = s.find(':');
    if (colon == std::string::npos || s.find(':', colon + 1) != std::string::npos) return std::nullopt;
    auto field = [](std::string f, uint16_t& out) {
        if (f.size() > 2 && f[0] == '0' && (f[1] == 'x' || f[1] == 'X')) f = f.substr(2);
        if (f.empty() || f.size() > 4) return false;
        unsigned v = 0;
        for (char c : f) { int h = hexval(c); if (h < 0) return false; v = v * 16 + static_cast<unsigned>(h); }
        out = static_cast<uint16_t>(v);
        return true;
    };
    PciId id;
    if (!field(s.substr(0, colon), id.vendor) || !field(s.substr(colon + 1), id.device)) return std::nullopt;
    if (id.vendor == 0) return std::nullopt;
    return id;
}

// Canonical lowercase 4+4 digit form: "1002:731f".
inline std::string format_vendor_device(PciId id) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (int sh = 12; sh >= 0; sh -= 4) o += d[(id.vendor >> sh) & 0xF];
    o += ':';
    for (int sh = 12; sh >= 0; sh -= 4) o += d[(id.device >> sh) & 0xF];
    return o;
}

inline const char* vendor_name(uint16_t v) {
    switch (v) { case 0x10de: return "NVIDIA"; case 0x1002: return "AMD"; case 0x8086: return "Intel"; default: return "GPU"; }
}

// Value for MESA_VK_DEVICE_SELECT from the setting: "" / "auto" -> nullopt (unset), a valid id ->
// canonical id, anything else -> nullopt with ok=false.
inline std::optional<std::string> env_value_for(const std::string& setting, bool& ok) {
    ok = true;
    size_t b = setting.find_first_not_of(" \t");
    std::string t = b == std::string::npos ? "" : setting.substr(b);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    for (auto& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t.empty() || t == "auto") return std::nullopt;
    auto id = parse_vendor_device(t);
    if (!id) { ok = false; return std::nullopt; }
    return format_vendor_device(*id);
}

// AMD's vGPU output is known-wrong on RDNA1 (Navi10) so far: flag it for the UI.
inline bool experimental(PciId id) { return id.vendor != 0x10de; }

}  // namespace wsm::runtime::gpu
