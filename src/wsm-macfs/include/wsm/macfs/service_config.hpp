#pragma once
// macfs.conf (docs/mac-in-windows.md, "Config file"): parsing, validation and the text forwarded to the Mac daemon.
// Portable, tested on Linux.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wsm::macfs {

struct FolderExport {
    std::string name;       // as shown in Explorer
    std::string mac_path;   // absolute path on the Mac
    bool read_only = false;
};

struct ServiceConfig {
    bool enabled = true;
    std::string mount = "M:";       // "X:" or a folder
    bool home = true;
    bool disk = false;
    bool read_only = false;
    bool hide_mac_files = true;
    std::string user;               // Mac short name; empty = the logged-in user
    std::vector<FolderExport> folders;

    bool operator==(const ServiceConfig&) const = default;
};
bool operator==(const FolderExport& a, const FolderExport& b);

// Parses the file text. Unknown keys and malformed lines go to errors (one message each, with the line number) and
// are otherwise ignored, so a typo does not take the drive away; a config is "bad" only if nothing would be exported.
ServiceConfig parse_service_config(std::string_view text, std::vector<std::string>& errors);

// Text for the Mac daemon (hdr.config): only the keys the Mac uses (home, disk, read_only, folder, user), in a stable
// order, so an unchanged config produces the same text and does not restart the Mac side.
std::string guest_config_text(const ServiceConfig& c);

// The names Windows shows at the root, in order ("Home", "Macintosh HD", folders...). Mirrors macfs_parse_config.
std::vector<std::string> export_names(const ServiceConfig& c);

// "M:" / "m" / "M:\" -> "M:"; a folder path is returned unchanged (minus a trailing backslash). "" if invalid.
std::string normalize_mount(std::string_view m);
bool mount_is_drive(std::string_view normalized);

// Serialize back to the file format (used by tests and the "write defaults" path).
std::string format_service_config(const ServiceConfig& c);

}  // namespace wsm::macfs
