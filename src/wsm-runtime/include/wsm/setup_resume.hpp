#pragma once
#include <cstdint>
#include <sstream>
#include <string>
namespace wsm::runtime {
// Older builds did not write wsm-installing. Recover their last recorded launch,
// but never treat a new VM, a failed installer or account setup as an active install.
inline bool legacy_install_needs_resume(const std::string& log) {
    bool pending = false;
    std::istringstream input(log); std::string line;
    while (std::getline(input, line)) {
        if (line.find("[downloading]") != std::string::npos || line.find("[creating]") != std::string::npos ||
            line.find("[disk]") != std::string::npos || line.find("[copying]") != std::string::npos ||
            line.find("[first_boot]") != std::string::npos || line.find("[finishing]") != std::string::npos ||
            line.find("[ready]") != std::string::npos ||
            line.find("installer reported an error") != std::string::npos ||
            line.find("the installation stopped: macOS restarted into Recovery") != std::string::npos ||
            line.find("couldn't start the macOS installation command") != std::string::npos ||
            line.find("typing into the macOS installer kept arriving garbled") != std::string::npos) pending = false;
        if (line.find("guest$ ") != std::string::npos && line.find("/Resources/startosinstall") != std::string::npos &&
            line.find("--agreetolicense --volume") != std::string::npos) pending = true;
    }
    return pending;
}
// A first boot that shows no picture (some AMD PCs): macOS runs with the screen black. True once
// the screen has stayed dark for `limit` seconds while the disk grew by less than 100 MB, with
// macOS fully written. Growth counts from the latest 100 MB step, not from when it went dark: the
// installer itself is dark and writes ~20 GB, which must not count against the quiet wait.
struct DarkFirstBoot {
    int since = -1;          // dark, without 100 MB of growth, since
    uint64_t size = 0;       // disk size at `since`
    bool update(bool dark, int t, uint64_t size_now, int limit) {
        if (!dark) { since = -1; return false; }
        if (since < 0 || size_now >= size + 100000000ull) { since = t; size = size_now; }
        return t - since >= limit && size_now >= 36000000000ull;
    }
};
// The VM restarted into Recovery while macOS was installing, so nothing installs any more (#294).
// True once Recovery's own screen has stayed for `limit` seconds without 100 MB of disk growth.
struct BackInRecovery {
    int since = -1;
    uint64_t size = 0;       // disk size at `since`
    bool update(bool recovery, int t, uint64_t size_now, int limit) {
        if (!recovery) { since = -1; return false; }
        if (since < 0 || size_now >= size + 100000000ull) { since = t; size = size_now; }
        return t - since >= limit;
    }
};
}
