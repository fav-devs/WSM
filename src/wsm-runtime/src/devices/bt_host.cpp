// bt_host.cpp - see include/wsm/devices/bluetooth/bt_host.hpp.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "wsm/bus/wsm_bus_proto.h"
#include "wsm/devices/bluetooth/bt_config.hpp"
#include "wsm/devices/bluetooth/bt_host.hpp"
#include "wsm/devices/bluetooth/bt_link.hpp"

namespace wsm::devices::bt {

struct BtHost::Impl {
    std::string vm, identity;
    HANDLE section = nullptr, ev_ctrl = nullptr, ev_dev = nullptr, ev_wake = nullptr;
    void* view = nullptr;
    LinkView link;
    std::string error;                   // why create() failed
    bool reopened = false;               // create() kept a link QEMU already had

    std::thread th;
    std::atomic<bool> quit{false};

    mutable std::mutex mu;               // tasks, status, note
    std::deque<ControllerTask> tasks;    // backend -> controller thread
    std::string status = "bluetooth: not started";
    std::string note;                    // the backend's last remark (radio off, ...)
    std::atomic<uint32_t> last_dev_alive{0};
    std::atomic<uint64_t> dev_alive_ms{0};

    ~Impl() {
        stop();
        if (view) UnmapViewOfFile(view);
        for (HANDLE h : {section, ev_ctrl, ev_dev, ev_wake})
            if (h) CloseHandle(h);
    }

    void stop() {
        quit = true;
        if (ev_wake) SetEvent(ev_wake);
        if (th.joinable()) th.join();
    }

    void post(ControllerTask t) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (tasks.size() > 20000) return;   // the controller thread is stuck: never grow without bound
            tasks.push_back(std::move(t));
        }
        SetEvent(ev_wake);
    }

    void run() {
        auto backend = make_winrt_backend([this](ControllerTask t) { post(std::move(t)); },
                                          [this](std::string n) {
                                              std::lock_guard<std::mutex> lk(mu);
                                              note = std::move(n);
                                          });
        Controller ctl(controller_config(identity, vm), *backend);
        std::deque<hci::Packet> pending;   // for macOS, not yet in the ring (it was full)
        std::vector<uint8_t> buf;
        uint32_t resets = link.load(&wsmbt_hdr::dev_resets);
        uint64_t last_second = 0;
        while (!quit) {
            HANDLE hs[2] = {ev_ctrl, ev_wake};
            WaitForMultipleObjects(2, hs, FALSE, 50);
            if (quit) break;
            const uint64_t now = GetTickCount64();
            if (const uint32_t r = link.load(&wsmbt_hdr::dev_resets); r != resets) {   // the Mac reset the dongle
                resets = r;
                ctl.usb_reset(now);
                pending.clear();
            }
            uint8_t type = 0;
            for (int i = 0; i < 512; i++) {
                const int32_t n = link.pop(type, buf);
                if (n == 0) break;
                if (n > 0) ctl.from_host(type, buf, now);
            }
            std::deque<ControllerTask> work;
            {
                std::lock_guard<std::mutex> lk(mu);
                work.swap(tasks);
            }
            for (auto& t : work) t(ctl);
            ctl.tick(now);
            for (auto& p : ctl.out()) pending.push_back(std::move(p));
            ctl.out().clear();
            bool sent = false;
            while (!pending.empty() && link.push(pending.front().type, pending.front().data.data(), static_cast<uint32_t>(pending.front().data.size()))) {
                pending.pop_front();
                sent = true;
            }
            if (pending.size() > 4096) {   // QEMU is not reading (macOS stopped polling the dongle): drop the oldest
                while (pending.size() > 4096) pending.pop_front();
                link.bump(&wsmbt_hdr::dropped_c2h);
            }
            if (sent) SetEvent(ev_dev);
            if (now - last_second >= 1000) {
                last_second = now;
                link.bump(&wsmbt_hdr::ctrl_alive);
                const uint32_t a = link.load(&wsmbt_hdr::dev_alive);
                if (a != last_dev_alive) {
                    last_dev_alive = a;
                    dev_alive_ms = now;
                }
                update_status(ctl, now);
            }
        }
        // the backend closes Windows' scan and connections when it goes (end of scope)
    }

    void update_status(const Controller& ctl, uint64_t now) {
        const auto& s = ctl.stats();
        char head[160];
        std::snprintf(head, sizeof(head), "bluetooth: QEMU %s, %llu commands", now - dev_alive_ms < 3000 ? "reading" : "not reading",
                      static_cast<unsigned long long>(s.commands));
        std::string line = head;
        if (s.unknown_commands) {
            line += " (" + std::to_string(s.unknown_commands) + " unknown:";
            for (uint16_t op : s.unknown_opcodes) {
                char o[8];
                std::snprintf(o, sizeof(o), " %04x", op);
                line += o;
            }
            line += ")";
        }
        if (!s.vendor_opcodes.empty()) {
            line += " (vendor:";
            for (uint16_t op : s.vendor_opcodes) {
                char o[8];
                std::snprintf(o, sizeof(o), " %04x", op);
                line += o;
            }
            line += ")";
        }
        if (!s.recent_opcodes.empty()) {   // where macOS's init got to (or stopped)
            line += " (last:";
            for (uint16_t op : s.recent_opcodes) {
                char o[8];
                std::snprintf(o, sizeof(o), " %04x", op);
                line += o;
            }
            line += ")";
        }
        line += "; " + usb_diag(link.load(&wsmbt_hdr::usb_cmds), link.load(&wsmbt_hdr::usb_stalls), link.load_stall(0),
                                link.load_stall(1), link.load(&wsmbt_hdr::usb_config));
        line += ctl.scanning() ? "; scanning" : "; not scanning";
        line += ", " + std::to_string(s.adv_reports) + " advertisements, " + std::to_string(s.connections) + " connections";
        std::lock_guard<std::mutex> lk(mu);
        if (!note.empty()) line += "; Windows: " + note;
        status = std::move(line);
    }
};

BtHost::BtHost(std::string vm_name, std::string identity) : impl_(std::make_unique<Impl>()) {
    impl_->vm = std::move(vm_name);
    impl_->identity = std::move(identity);
}
BtHost::~BtHost() = default;

int32_t BtHost::create() {
    Impl& m = *impl_;
    const auto fail = [&m](int32_t rc, const std::string& what) {
        m.error = what;
        return rc;
    };
    const auto win = [](const char* call) {
        const DWORD e = GetLastError();   // before anything below can change it
        return std::string(call) + " failed (Windows error " + std::to_string(e) + ")";
    };
    if (m.section) return fail(WSMBUS_E_INVAL, "create() called twice");
    if (m.vm.empty() || m.vm.size() > 64) return fail(WSMBUS_E_INVAL, "VM name '" + m.vm + "' is empty or longer than 64");
    for (char c : m.vm)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return fail(WSMBUS_E_INVAL, "VM name '" + m.vm + "' has characters other than letters, digits, '-' and '_'");
    const std::wstring base = L"Local\\WSM.Bt." + std::wstring(m.vm.begin(), m.vm.end());
    const uint64_t size = wsmbt_total_bytes(WSMBT_RING_BYTES);
    m.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                   static_cast<DWORD>(size), (base + L".shm").c_str());
    if (!m.section) return fail(WSMBUS_E_IO, win("CreateFileMappingW"));
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    m.view = MapViewOfFile(m.section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!m.view) return fail(WSMBUS_E_IO, win("MapViewOfFile"));
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(m.view, &mi, sizeof(mi))) return fail(WSMBUS_E_IO, win("VirtualQuery"));
    // wsmd restarted while QEMU kept the link open: keep it (QEMU holds this layout); never re-initialize under it
    const auto addr = bd_addr_for(m.vm);
    const auto opened = m.link.open_section(m.view, mi.RegionSize, existed, addr.data());
    if (opened == LinkView::Opened::Failed)
        return fail(WSMBUS_E_IO, "the section is " + std::to_string(mi.RegionSize) + " bytes, the link needs " + std::to_string(size) +
                                 (existed ? " (an older one still held by another process?)" : ""));
    m.reopened = opened == LinkView::Opened::Kept;
    m.ev_ctrl = CreateEventW(nullptr, FALSE, FALSE, (base + L".ctrl").c_str());
    if (!m.ev_ctrl) return fail(WSMBUS_E_IO, win("CreateEventW(.ctrl)"));
    m.ev_dev = CreateEventW(nullptr, FALSE, FALSE, (base + L".dev").c_str());
    if (!m.ev_dev) return fail(WSMBUS_E_IO, win("CreateEventW(.dev)"));
    m.ev_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m.ev_wake) return fail(WSMBUS_E_IO, win("CreateEventW"));
    m.error.clear();
    return 0;
}

const std::string& BtHost::error() const { return impl_->error; }
bool BtHost::reopened() const { return impl_->reopened; }

void BtHost::start() {
    Impl& m = *impl_;
    if (!m.link.valid() || m.th.joinable()) return;
    m.quit = false;
    m.dev_alive_ms = GetTickCount64();
    m.th = std::thread([&m] { m.run(); });
}

void BtHost::stop() { impl_->stop(); }

bool BtHost::qemu_alive() const { return GetTickCount64() - impl_->dev_alive_ms < 3000; }

std::string BtHost::status_line() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->status;
}

} // namespace wsm::devices::bt
