#include "win_host.hpp"

#include "wsm_rev_ring.h"

namespace wsm::macfs {

SharedRegion::~SharedRegion() {
    if (base_) UnmapViewOfFile(base_);
    if (map_) CloseHandle(map_);
    if (to_guest_) CloseHandle(to_guest_);
    if (to_host_) CloseHandle(to_host_);
}

size_t SharedRegion::size() const { return WSMFS_REV_SIZE; }

bool SharedRegion::open(const std::wstring& name, std::string& err) {
    if (base_) return true;
    HANDLE m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
    if (!m) {
        const DWORD e = GetLastError();
        err = e == ERROR_FILE_NOT_FOUND ? "no shared region: the VM is off or its wsm-fs-pci device lacks rev=on"
                                        : "cannot open the shared region (error " + std::to_string(e) + ")";
        return false;
    }
    void* b = MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, WSMFS_REV_SIZE);
    if (!b) {
        err = "cannot map the shared region (error " + std::to_string(GetLastError()) + "): QEMU built from older sources?";
        CloseHandle(m);
        return false;
    }
    if (const char* g = wsmr_check_geometry(b, WSMFS_REV_SIZE)) {
        err = std::string("shared region: ") + g;
        UnmapViewOfFile(b);
        CloseHandle(m);
        return false;
    }
    const std::wstring ng = name + L".ToGuest", nh = name + L".ToHost";
    HANDLE eg = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, ng.c_str());
    HANDLE eh = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, nh.c_str());
    if (!eg || !eh) {
        err = "cannot open the doorbell events (error " + std::to_string(GetLastError()) + ")";
        if (eg) CloseHandle(eg);
        if (eh) CloseHandle(eh);
        UnmapViewOfFile(b);
        CloseHandle(m);
        return false;
    }
    map_ = m; base_ = b; to_guest_ = eg; to_host_ = eh;
    return true;
}

uint32_t SharedRegion::qemu_pid() const {
    return base_ ? wsmr_ld32(&wsmr_hdr(base_)->qemu_pid) : 0;
}

WinRevHost::~WinRevHost() {
    if (proc_) CloseHandle(proc_);
}

void WinRevHost::wake_guest() { SetEvent(r_.to_guest()); }

void WinRevHost::wait_doorbell(uint32_t timeout_ms) { WaitForSingleObject(r_.to_host(), timeout_ms); }

// The doorbell event is auto-reset and shared with QEMU's RDOORBELL: setting it ourselves only makes the pump look
// at the rings once more, which is always harmless.
void WinRevHost::wake_self() { SetEvent(r_.to_host()); }

uint64_t WinRevHost::now_ms() {
    // Excludes time the machine slept: a laptop waking up must not see every heartbeat as 8 hours old.
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t);
    return t / 10000;
}

bool WinRevHost::device_alive() {
    const uint32_t pid = r_.qemu_pid();
    if (!pid) return false;
    if (pid != watched_pid_ || !proc_) {
        if (proc_) { CloseHandle(proc_); proc_ = nullptr; }
        watched_pid_ = pid;
        proc_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
        // A QEMU we may not open (another user, elevated) is assumed alive: the heartbeat still catches a dead guest.
        proc_alive_ = proc_ != nullptr || GetLastError() == ERROR_ACCESS_DENIED;
        if (!proc_) return proc_alive_;
    }
    if (!proc_) return proc_alive_;
    return WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT;
}

}  // namespace wsm::macfs
