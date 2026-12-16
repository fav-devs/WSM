#pragma once
// WSM Companion, the Windows half (docs/companion.md): what the Mac sees of this PC (the W snapshot)
// and what an allowed L request does. The rules themselves (ids, paths, allowlist) are in
// wsm/companion_model.hpp; this file only gathers data from Windows and acts.
#include <cstdint>
#include <string>
#include <vector>

#include "wsm/companion_model.hpp"

namespace wsm::runtime::companion_host {

// The drive letters WebDavServer serves under ~/Windows (fixed and removable drives).
std::vector<std::string> shared_drive_letters();

struct HostFacts {
    std::string vm_state;      // "running", "paused", ...
    int guest_cpus = 0;
    int guest_ram_mb = 0;
};

// Builds the snapshot. The app scan (Start-menu shortcuts + their targets, Store apps from
// shell:AppsFolder) is cached for a minute;
// windows, running state and memory are read on every call (a few ms). Call from one thread.
class SnapshotBuilder {
public:
    companion::Snapshot build(const HostFacts& facts, const std::string& share_root, int64_t now_ms);
private:
    struct App { std::string id, name, launch, target_lower, family; };   // launch: .lnk path or packaged AUMID
    std::vector<App> apps_;
    int64_t apps_at_ms_ = -1;
};

// Performs an allowed decision: an app (its Start-menu shortcut, or a Store app's AUMID), a window (to the front), a file
// (default app) or folder (Explorer) after re-checking its final path, or a URL. Returns false with a
// reason. Initializes COM for the calling thread; call it off the HTTP and watch threads.
bool perform(const companion::Decision& d, const std::vector<std::string>& shared_drives, std::string& err);

}  // namespace wsm::runtime::companion_host
