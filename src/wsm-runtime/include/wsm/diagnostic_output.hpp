#pragma once
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace wsm::runtime {
// Snapshot the end once: a busy log may keep growing while the report is being built.
inline std::string read_diagnostic_tail(const std::filesystem::path& path, std::streamoff limit) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return "(missing)\n";
    const std::streamoff end = in.tellg();
    if (end < 0) return "(missing)\n";
    if (end == 0 || limit <= 0) return {};
    const auto count = end < limit ? end : limit;
    if (!in.seekg(end - count, std::ios::beg)) return "(missing)\n";
    std::string bytes(static_cast<std::size_t>(count), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(count));
    bytes.resize(static_cast<std::size_t>(in.gcount()));  // The file may have been truncated.
    return bytes;
}

inline bool write_diagnostic_report(const std::vector<std::filesystem::path>& directories,
                                    const std::string& filename, const std::string& text,
                                    std::string& output_path) {
    for (const auto& dir : directories) {
        if (dir.empty()) continue;
        const auto file = dir / filename;
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) continue;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) continue;
        const auto utf8 = file.u8string();
        output_path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        return true;
    }
    return false;
}
}
