#pragma once
// Windows end of the shared region that QEMU's wsm-fs-pci (rev=on) creates: the named file mapping, the two doorbell
// events and the QEMU process watch. Windows only.
#include <windows.h>

#include <cstdint>
#include <string>

#include "wsm/macfs/rev_client.hpp"

namespace wsm::macfs {

class SharedRegion {
public:
    SharedRegion() = default;
    ~SharedRegion();
    SharedRegion(const SharedRegion&) = delete;
    SharedRegion& operator=(const SharedRegion&) = delete;

    // Opens "<name>", "<name>.ToGuest" and "<name>.ToHost". false (with a message) if QEMU has not created them (the VM
    // is off or runs without rev=on) or the geometry is wrong. Once open, the region stays open for the life of this
    // object: a restarted QEMU opens the same objects again (the names live as long as someone holds them).
    bool open(const std::wstring& name, std::string& err);
    bool is_open() const { return base_ != nullptr; }
    void* base() const { return base_; }
    size_t size() const;
    HANDLE to_guest() const { return to_guest_; }
    HANDLE to_host() const { return to_host_; }
    uint32_t qemu_pid() const;

private:
    HANDLE map_ = nullptr, to_guest_ = nullptr, to_host_ = nullptr;
    void* base_ = nullptr;
};

class WinRevHost : public RevHost {
public:
    explicit WinRevHost(SharedRegion& r) : r_(r) {}
    ~WinRevHost() override;
    void wake_guest() override;
    void wait_doorbell(uint32_t timeout_ms) override;
    void wake_self() override;
    uint64_t now_ms() override;
    bool device_alive() override;

private:
    SharedRegion& r_;
    uint32_t watched_pid_ = 0;
    HANDLE proc_ = nullptr;
    bool proc_alive_ = false;
};

}  // namespace wsm::macfs
