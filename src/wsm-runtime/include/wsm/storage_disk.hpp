#pragma once
// Native dev disk (docs/native-storage.md, design A): a second virtual disk that macOS mounts as a
// real local volume (APFS, formatted by the guest), so git/Xcode/node run at local-disk speed.
// Pure functions only: command builders and state handling, no I/O, so they are unit-testable.
// Off by default: nothing here runs unless the user types `wsm storage ...`.
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime::storage {

enum class Attach { Usb, VirtioBlkColdPlug };

struct DevDisk {
    std::string image;                // absolute Windows path of the image file
    std::string format = "raw";       // raw | qcow2 | vhdx
    uint64_t size_gib = 64;
    std::string id = "wsmdev0";       // blockdev node-name; the device id is id + "-dev"
};

inline bool valid_format(const std::string& f) { return f == "raw" || f == "qcow2" || f == "vhdx"; }
inline std::string device_id(const DevDisk& d) { return d.id + "-dev"; }

inline std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\' || c == '"') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}
// QEMU on Windows wants forward slashes in JSON file names and commas doubled only on the CLI.
inline std::string slash_path(std::string p) { for (auto& c : p) if (c == '\\') c = '/'; return p; }

// qemu-img arguments to create the image. (Windows can only mount a VHDX that is not NTFS-sparse and only with admin; see docs.)
inline std::vector<std::string> qemu_img_create_args(const DevDisk& d) {
    std::vector<std::string> a{"create", "-f", d.format};
    if (d.format == "vhdx") { a.push_back("-o"); a.push_back("subformat=dynamic"); }
    a.push_back(slash_path(d.image));
    a.push_back(std::to_string(d.size_gib) + "G");
    return a;
}

// Hot-add over QMP. USB is the only attach that macOS notices while running here: the q35
// machine's one pcie-root-port has no id and PCI hot-plug is not enabled in the guest ACPI.
// Reversible: detach_commands() removes it again.
inline std::vector<std::string> attach_commands(const DevDisk& d) {
    std::string drv = d.format;
    return {
        "{\"execute\":\"blockdev-add\",\"arguments\":{\"node-name\":\"" + json_escape(d.id) + "\",\"driver\":\"" + drv +
            "\",\"cache\":{\"direct\":false},\"file\":{\"driver\":\"file\",\"filename\":\"" + json_escape(slash_path(d.image)) + "\"}}}",
        "{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-storage\",\"id\":\"" + json_escape(device_id(d)) +
            "\",\"drive\":\"" + json_escape(d.id) + "\",\"bus\":\"xhci.0\"}}",
    };
}
// The guest must eject the volume first (diskutil eject), otherwise macOS reports an unsafe removal.
inline std::vector<std::string> detach_commands(const DevDisk& d) {
    return {
        "{\"execute\":\"device_del\",\"arguments\":{\"id\":\"" + json_escape(device_id(d)) + "\"}}",
        "{\"execute\":\"blockdev-del\",\"arguments\":{\"node-name\":\"" + json_escape(d.id) + "\"}}",
    };
}

// Cold-plug alternative for vm.toml extra_args (needs a VM restart): virtio-blk is an internal
// disk for macOS, so TCC "Removable Volumes" prompts do not apply, and it is much faster than USB.
inline std::vector<std::string> cold_plug_extra_args(const DevDisk& d, int pci_addr = 9) {
    return {"-drive", "id=" + d.id + ",if=none,format=" + d.format + ",file=" + slash_path(d.image),
            "-device", "virtio-blk-pci,drive=" + d.id + ",addr=0x" + std::string(1, "0123456789abcdef"[pci_addr & 15])};
}

// Does a QMP reply carry "return" (success)?
inline bool qmp_ok(const std::string& reply) { return reply.find("\"return\"") != std::string::npos && reply.find("\"error\"") == std::string::npos; }

// The block devices query-block reports: is our node attached right now?
inline bool is_attached(const std::string& query_block_reply, const DevDisk& d) {
    return query_block_reply.find("\"node-name\": \"" + d.id + "\"") != std::string::npos ||
           query_block_reply.find("\"node-name\":\"" + d.id + "\"") != std::string::npos;
}

// Handoff states: the image is owned by exactly one side.
enum class Owner { Mac, Windows, None };
// While QEMU runs the image is open by QEMU (Mac). Windows may touch it only if QEMU is not running
// and nothing is attached; this is the rule the CLI enforces before `wsm storage mount-windows`.
inline Owner owner(bool vm_running, bool attached) {
    if (vm_running && attached) return Owner::Mac;
    if (!vm_running) return Owner::Windows;
    return Owner::None;
}
inline const char* owner_name(Owner o) { return o == Owner::Mac ? "mac" : o == Owner::Windows ? "windows" : "none"; }

// guest-side format command run over ssh (alias wsm): APFS, case-insensitive default, GPT.
inline std::string guest_format_command(const std::string& label) {
    std::string safe;
    for (char c : label) if (isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') safe += c;
    if (safe.empty()) safe = "WSMDEV";
    return "d=$(diskutil list external | awk '/^\\/dev\\/disk/ {print $1; exit}') && sudo -n diskutil eraseDisk APFS " + safe + " GPT \"$d\"";
}

// Eject every external disk before the QMP detach (best effort, so macOS sees a clean removal).
inline std::string guest_eject_command() {
    return "for d in $(diskutil list external | awk '/^[/]dev[/]disk/ {print $1}'); do sudo -n diskutil eject \"$d\"; done";
}

}  // namespace wsm::runtime::storage
