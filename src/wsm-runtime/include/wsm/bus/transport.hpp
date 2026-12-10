#pragma once
// How the host side reaches the shared memory and the guest's interrupt. Two implementations:
//   LoopbackTransport  (this file)            in-process, for tests: both sides in one process, signals via condvars.
//   WinBusTransport    (win_transport.hpp)    the named section + events that QEMU's wsm-bus-pci device creates.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

namespace wsm::bus {

class Transport {
public:
    virtual ~Transport() = default;
    virtual uint8_t* shm() = 0;
    virtual uint64_t size() const = 0;
    // Raise the guest interrupt (QEMU turns it into an MSI).
    virtual void interrupt_guest() = 0;
    // Wait until the guest rings the doorbell or timeout_ms passes. Returns true if a doorbell came.
    virtual bool wait_doorbell(uint32_t timeout_ms) = 0;
};

// Both ends in one process. The "guest" end is driven by the test through the members below.
class LoopbackTransport : public Transport {
public:
    explicit LoopbackTransport(uint64_t size) : size_(size), mem_(static_cast<uint8_t*>(alloc(size))) { std::memset(mem_.get(), 0, size); }
    uint8_t* shm() override { return mem_.get(); }
    uint64_t size() const override { return size_; }
    void interrupt_guest() override { signal(irq_, irq_count_); }
    bool wait_doorbell(uint32_t timeout_ms) override { return wait(doorbell_, timeout_ms); }
    // guest end
    void doorbell() { signal(doorbell_, doorbell_count_); }
    bool wait_irq(uint32_t timeout_ms) { return wait(irq_, timeout_ms); }
    uint64_t irq_count() const { return irq_count_; }
    uint64_t doorbell_count() const { return doorbell_count_; }

private:
    struct Event { std::mutex m; std::condition_variable cv; bool set = false; };
    struct Free { void operator()(uint8_t* p) const { std::free(p); } };
    static void* alloc(uint64_t size) {
        void* p = std::malloc(static_cast<size_t>(size));   // malloc is 16-byte aligned; the layout only needs 8
        if (!p) throw std::bad_alloc();
        return p;
    }
    void signal(Event& e, uint64_t& count) {
        std::lock_guard<std::mutex> lk(e.m);
        e.set = true;
        count++;
        e.cv.notify_all();
    }
    bool wait(Event& e, uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lk(e.m);
        bool got = e.cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return e.set; });
        e.set = false;
        return got;
    }

    uint64_t size_;
    std::unique_ptr<uint8_t, Free> mem_;
    Event irq_, doorbell_;
    uint64_t irq_count_ = 0, doorbell_count_ = 0;
};

} // namespace wsm::bus
