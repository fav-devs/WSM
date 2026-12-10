// wsm-macfs-probe: read-only look at the reverse channel's shared region (Windows). It never attaches, never writes the
// region and never changes a session; "kick" only sets the host->guest doorbell event once. For checking the QEMU device
// (rev=on) before the Mac daemon and wsm-macfs.exe exist, and for diagnostics later.
//   wsm-macfs-probe [--name Local\WSM-MacFS] info | watch [seconds] | kick
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "wsm_rev_ring.h"

namespace {
const char* qemu_state(DWORD pid, std::string& image) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!p) return "not running";
    char buf[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    if (QueryFullProcessImageNameA(p, 0, buf, &n)) image = buf;
    const DWORD w = WaitForSingleObject(p, 0);
    CloseHandle(p);
    return w == WAIT_TIMEOUT ? "running" : "exited";
}

void print_info(void* base) {
    const auto* h = wsmr_hdr(base);
    const char* geo = wsmr_check_geometry(base, WSMFS_REV_SIZE);
    std::string image;
    std::printf("geometry      : %s\n", geo ? geo : "ok (version 1)");
    std::printf("qemu pid      : %lu (%s%s%s)\n", (unsigned long)h->qemu_pid, qemu_state(h->qemu_pid, image),
                image.empty() ? "" : ", ", image.c_str());
    std::printf("dev_epoch     : %lu   (+1 at every Mac reboot / device reset)\n", (unsigned long)h->dev_epoch);
    std::printf("host          : epoch %lu, ack %lu, ready %lu, sleeping %lu, heartbeat %llu, config_gen %lu\n",
                (unsigned long)h->host_epoch, (unsigned long)h->host_ack, (unsigned long)h->ready, (unsigned long)h->host_sleeping,
                (unsigned long long)h->host_heartbeat, (unsigned long)h->config_gen);
    std::printf("guest         : epoch %lu, ack %lu, sleeping %lu, heartbeat %llu, status 0x%lx, config_gen %lu, pid %lu\n",
                (unsigned long)h->guest_epoch, (unsigned long)h->guest_ack, (unsigned long)h->guest_sleeping,
                (unsigned long long)h->guest_heartbeat, (unsigned long)h->guest_status, (unsigned long)h->guest_config_gen,
                (unsigned long)h->guest_pid);
    std::printf("session       : %s\n", wsmr_session_valid(base) ? "VALID" : "not valid");
    char info[sizeof h->guest_info + 1] = {}, msg[sizeof h->guest_msg + 1] = {};
    std::memcpy(info, h->guest_info, sizeof h->guest_info);
    std::memcpy(msg, h->guest_msg, sizeof h->guest_msg);
    std::printf("guest info    : %s\n", info[0] ? info : "-");
    std::printf("guest message : %s\n", msg[0] ? msg : "-");
}
}  // namespace

int main(int argc, char** argv) {
    std::string name = "Local\\WSM-MacFS", cmd = "info";
    int secs = 10;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!std::strcmp(argv[i], "info") || !std::strcmp(argv[i], "watch") || !std::strcmp(argv[i], "kick")) cmd = argv[i];
        else if (cmd == "watch" && std::atoi(argv[i]) > 0) secs = std::atoi(argv[i]);
        else { std::fprintf(stderr, "usage: wsm-macfs-probe [--name %s] info | watch [seconds] | kick\n", name.c_str()); return 2; }
    }
    HANDLE map = OpenFileMappingA(FILE_MAP_READ, FALSE, name.c_str());
    if (!map) {
        std::fprintf(stderr, "%s: no shared region (error %lu). Is the VM running with wsm-fs-pci,...,rev=on?\n", name.c_str(),
                     GetLastError());
        return 1;
    }
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, WSMFS_REV_SIZE);
    if (!base) {
        std::fprintf(stderr, "%s: cannot map %u bytes (error %lu): a QEMU built from an older source?\n", name.c_str(),
                     (unsigned)WSMFS_REV_SIZE, GetLastError());
        return 1;
    }
    int rc = 0;
    if (cmd == "info") {
        print_info(base);
    } else if (cmd == "watch") {
        const auto* h = wsmr_hdr(base);
        uint64_t last_ghb = h->guest_heartbeat, last_hhb = h->host_heartbeat;
        uint32_t last_dev = h->dev_epoch, last_ge = h->guest_epoch;
        for (int t = 0; t < secs; ++t) {
            Sleep(1000);
            const uint64_t ghb = h->guest_heartbeat, hhb = h->host_heartbeat;
            std::printf("t=%2ds dev_epoch %lu%s guest_epoch %lu%s guest hb %+lld host hb %+lld session %s\n", t + 1,
                        (unsigned long)h->dev_epoch, h->dev_epoch != last_dev ? " (changed)" : "", (unsigned long)h->guest_epoch,
                        h->guest_epoch != last_ge ? " (changed)" : "", (long long)(ghb - last_ghb), (long long)(hhb - last_hhb),
                        wsmr_session_valid(base) ? "VALID" : "-");
            std::fflush(stdout);
            last_ghb = ghb; last_hhb = hhb; last_dev = h->dev_epoch; last_ge = h->guest_epoch;
        }
    } else {   // kick
        const std::string ng = name + ".ToGuest", nh = name + ".ToHost";
        HANDLE to_guest = OpenEventA(EVENT_MODIFY_STATE, FALSE, ng.c_str());
        HANDLE to_host = OpenEventA(SYNCHRONIZE, FALSE, nh.c_str());
        if (!to_guest || !to_host) {
            std::fprintf(stderr, "cannot open the doorbell events (error %lu)\n", GetLastError());
            return 1;
        }
        std::printf("host->guest doorbell set (QEMU raises the interrupt only while the Mac side enabled RCTRL.IRQ)\n");
        SetEvent(to_guest);
        const DWORD w = WaitForSingleObject(to_host, 2000);
        std::printf("guest->host doorbell within 2 s: %s\n", w == WAIT_OBJECT_0 ? "yes" : "no (expected until the Mac daemon runs)");
        rc = 0;
    }
    UnmapViewOfFile(base);
    CloseHandle(map);
    return rc;
}
