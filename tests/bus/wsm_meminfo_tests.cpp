// Tests for the Windows side of adaptive memory (src/wsm-runtime/include/wsm/bus/meminfo.hpp, docs/adaptive-memory.md):
// settings, the seqlocked report blocks in the bus header (including a writer racing the reader), "PC is low", JSON.
#include <thread>
#include <vector>

#include "test_util.hpp"
#include "wsm/bus/meminfo.hpp"

using namespace wsm::bus;

// what WsmBus.kext does (gatedMemReport), in C++: seqlock write of the guest block
static void kext_write(uint8_t* shm, wsmbus_mem_guest g) {
    volatile wsmbus_mem_guest* b = mem::guest_block(shm);
    uint32_t seq = mem::detail::ld(b->seq) & ~1u;
    mem::detail::st(b->seq, seq + 1);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    g.magic = WSMBUS_MEM_GUEST_MAGIC;
    g.seq = seq + 1;
    std::memcpy(const_cast<wsmbus_mem_guest*>(b), &g, sizeof(g));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    mem::detail::st(b->seq, seq + 2);
}

static void test_settings() {
    mem::Settings s;
    CHECK_EQ(mem::settings_json(s), std::string("{\"adaptive\":true,\"limit_mib\":0,\"release\":\"auto\"}"));
    CHECK_EQ(mem::merge_settings(s, "{\"limit_mib\":6144}"), std::string());
    CHECK_EQ(s.limit_mib, 6144u);
    CHECK(s.adaptive);
    CHECK_EQ(mem::merge_settings(s, "{\"adaptive\":false}"), std::string());
    CHECK(!s.adaptive);
    CHECK_EQ(s.limit_mib, 6144u);
    CHECK(!mem::merge_settings(s, "{\"limit_mib\":1024}").empty());   // below 2 GB
    CHECK(!mem::merge_settings(s, "{\"limit_mib\":-1}").empty());
    CHECK(!mem::merge_settings(s, "{\"limit_mib\":2.5}").empty());
    CHECK(!mem::merge_settings(s, "{\"adaptive\":1}").empty());
    CHECK(!mem::merge_settings(s, "{\"bogus\":1}").empty());
    CHECK(!mem::merge_settings(s, "[]").empty());
    CHECK_EQ(s.limit_mib, 6144u);   // a refused change changes nothing
    CHECK(!s.adaptive);
    CHECK_EQ(mem::merge_settings(s, "{\"limit_mib\":0,\"adaptive\":true}"), std::string());
    CHECK_EQ(s.limit_mib, 0u);
}

static void test_blocks() {
    std::vector<uint8_t> shm(64 * 1024, 0);
    wsmbus_mem_guest g{};
    CHECK(!mem::read_guest(shm.data(), g));   // nothing written yet

    wsmbus_mem_guest w{};
    w.flags = WSMBUS_MEMF_ACTIVE | WSMBUS_MEMF_RELEASES;
    w.total_mib = 10240;
    w.used_mib = 2048;
    w.allowance_mib = 3072;
    w.balloon_mib = 7168;
    w.released_mib = 7168;
    w.action = 2;
    w.update_ns = 42;
    std::memset(w.reason, 'x', sizeof(w.reason));   // not terminated: the reader must cope
    kext_write(shm.data(), w);
    CHECK(mem::read_guest(shm.data(), g));
    CHECK_EQ(g.allowance_mib, 3072u);
    CHECK_EQ(std::strlen(g.reason), sizeof(g.reason) - 1);

    mem::Settings s;
    s.limit_mib = 4096;
    auto h = mem::make_host(s, 16384, 1000, 9000, 7);
    CHECK_EQ(h.flags, static_cast<uint32_t>(WSMBUS_MEMF_HOST_LOW));
    mem::write_host(shm.data(), h);
    const auto* hb = const_cast<const wsmbus_mem_host*>(mem::host_block(shm.data()));
    CHECK_EQ(hb->magic, WSMBUS_MEM_HOST_MAGIC);
    CHECK_EQ(hb->seq % 2, 0u);
    CHECK_EQ(hb->limit_mib, 4096u);
    CHECK_EQ(hb->qemu_ws_mib, 9000u);
    // the two blocks do not overlap, and both sit in the header's reserved bytes
    CHECK(mem::read_guest(shm.data(), g));
    CHECK_EQ(g.allowance_mib, 3072u);
    CHECK(WSMBUS_MEMINFO_OFF >= 88 && WSMBUS_MEMINFO_OFF + sizeof(wsmbus_mem_guest) + sizeof(wsmbus_mem_host) <= 4096);
    s.adaptive = false;
    CHECK_EQ(mem::make_host(s, 16384, 8000, 0, 0).flags, static_cast<uint32_t>(WSMBUS_MEMF_HOST_OFF));

    // the balloon= QEMU was started with, as enum + 1 (0 = not told): wsm-memd's second source for the mode
    CHECK_EQ(hb->bal_mode, 0u);
    CHECK_EQ(mem::make_host(s, 16384, 8000, 0, 0, "trim-reset").bal_mode, static_cast<uint32_t>(WSMBUS_BAL_MODE_TRIM_RESET) + 1);
    CHECK_EQ(mem::make_host(s, 16384, 8000, 0, 0, "off").bal_mode, 1u);
    CHECK_EQ(mem::make_host(s, 16384, 8000, 0, 0, "bogus").bal_mode, 0u);
    for (const char* r : {"off", "discard", "reset", "decommit", "trim", "trim-reset"})
        CHECK_EQ(mem::release_name(mem::release_mode(r)), std::string(r));
    CHECK_EQ(mem::release_name(-1), std::string());
    CHECK_EQ(mem::release_name(9), std::string());
}

// `wsm memory verify` on a clone: this VM's QEMU first, else the one other VM's that runs, else none.
static void test_choose_qemu_pid() {
    CHECK_EQ(mem::choose_qemu_pid(42, {7}), 42u);
    CHECK_EQ(mem::choose_qemu_pid(0, {7}), 7u);
    CHECK_EQ(mem::choose_qemu_pid(0, {}), 0u);
    CHECK_EQ(mem::choose_qemu_pid(0, {7, 8}), 0u);   // two clones running: which one reports is not known
}

static void test_recover_started_release() {
    CHECK_EQ(mem::recover_started_release("trim-reset\n", 1000, 2000), std::string("trim-reset"));
    CHECK_EQ(mem::recover_started_release("off", 1000, 1000), std::string("off"));
    CHECK_EQ(mem::recover_started_release("trim-reset", 3000, 2000), std::string(""));   // written after QEMU began: not its start
    CHECK_EQ(mem::recover_started_release("bogus", 1000, 2000), std::string(""));
    CHECK_EQ(mem::recover_started_release("", 1000, 2000), std::string(""));
}

static void test_host_low() {
    CHECK(mem::host_low(16384, 1500));     // < 1.5 GB
    CHECK(!mem::host_low(16384, 2000));
    CHECK(mem::host_low(65536, 6000));     // < a tenth of 64 GB
    CHECK(!mem::host_low(65536, 7000));
}

// A writer changing the block as fast as it can: every successful read is one consistent snapshot.
static void test_no_torn_reads() {
    std::vector<uint8_t> shm(64 * 1024, 0);
    std::atomic<bool> stop{false};
    std::thread wr([&] {
        for (uint32_t i = 1; !stop; i++) {
            wsmbus_mem_guest w{};
            w.total_mib = w.used_mib = w.allowance_mib = w.target_mib = w.balloon_mib = i;
            w.update_ns = i;
            kext_write(shm.data(), w);
        }
    });
    int good = 0, torn = 0;
    for (int i = 0; i < 200000; i++) {
        wsmbus_mem_guest g{};
        if (!mem::read_guest(shm.data(), g)) continue;
        good++;
        if (g.total_mib != g.used_mib || g.used_mib != g.allowance_mib || g.allowance_mib != g.balloon_mib || g.update_ns != g.total_mib) torn++;
    }
    stop = true;
    wr.join();
    CHECK(good > 0);
    CHECK_EQ(torn, 0);
}

static void test_freshness_and_json() {
    mem::Freshness f;
    wsmbus_mem_guest g{};
    g.update_ns = 1;
    CHECK_EQ(f.age_ms(g, 1000), 0u);
    CHECK_EQ(f.age_ms(g, 4000), 3000u);
    g.update_ns = 2;
    CHECK_EQ(f.age_ms(g, 4500), 0u);
    CHECK_EQ(f.age_ms(g, 11000), 6500u);

    g.flags = WSMBUS_MEMF_ACTIVE;
    g.total_mib = 10240;
    g.used_mib = 2048;
    g.allowance_mib = 3072;
    g.action = 1;
    std::strcpy(g.reason, "in use \"grew\"");
    mem::Settings s;
    auto h = mem::make_host(s, 32768, 20000, 3500, 0);
    std::string js = mem::state_json(true, g, 6500, h);
    CHECK(js.find("\"reported\":true") != std::string::npos);
    CHECK(js.find("\"stale\":true") != std::string::npos);
    CHECK(js.find("\"active\":true") != std::string::npos);
    CHECK(js.find("\"releases\":false") != std::string::npos);
    CHECK(js.find("\"allowance_mib\":3072") != std::string::npos);
    CHECK(js.find("\"action\":\"grow\"") != std::string::npos);
    CHECK(js.find("\"reason\":\"in use \\\"grew\\\"\"") != std::string::npos);
    CHECK(js.find("\"pc_avail_mib\":20000") != std::string::npos);
    CHECK(js.find("\"pc_low\":false") != std::string::npos);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(js, v) && v.is_obj());
    js = mem::state_json(false, g, 0, h);
    CHECK_EQ(js, std::string("{\"reported\":false,\"pc_total_mib\":32768,\"pc_avail_mib\":20000,\"pc_low\":false,\"qemu_ws_mib\":3500}"));
    js = mem::state_json(false, g, 0, mem::make_host(s, 32768, 20000, 0, 0), "trim", "{\"verdict\":\"idle\"}");
    CHECK_EQ(js, std::string("{\"reported\":false,\"pc_total_mib\":32768,\"pc_avail_mib\":20000,\"pc_low\":false,"
                             "\"release\":\"trim\",\"verify\":{\"verdict\":\"idle\"}}"));
    CHECK(wsm::runtime::mj::parse(js, v) && v.is_obj());
}

// The host-side release setting: auto by default, only the modes that are safe on the shared section.
static void test_release_setting() {
    mem::Settings s;
    CHECK_EQ(s.release, std::string("auto"));
    CHECK(mem::valid_release("auto"));
    CHECK_EQ(mem::merge_settings(s, "{\"release\":\"trim\"}"), std::string());
    CHECK_EQ(s.release, std::string("trim"));
    CHECK_EQ(mem::merge_settings(s, "{\"release\":\"trim-reset\"}"), std::string());
    CHECK_EQ(s.release, std::string("trim-reset"));
    CHECK(!mem::merge_settings(s, "{\"release\":\"discard\"}").empty());    // private-RAM modes are not offered
    CHECK(!mem::merge_settings(s, "{\"release\":\"decommit\"}").empty());
    CHECK(!mem::merge_settings(s, "{\"release\":true}").empty());
    CHECK_EQ(s.release, std::string("trim-reset"));
    CHECK(mem::settings_json(s).find("\"release\":\"trim-reset\"") != std::string::npos);
    CHECK_EQ(mem::merge_settings(s, "{\"release\":\"off\"}"), std::string());
    CHECK(!mem::valid_release("") && mem::valid_release("off"));
}

// auto: trim-reset on WSM's shared-section RAM, discard on private RAM; the other modes as they are.
static void test_release_auto() {
    CHECK_EQ(mem::resolve_release("auto", true), std::string("trim-reset"));
    CHECK_EQ(mem::resolve_release("auto", false), std::string("discard"));
    CHECK_EQ(mem::resolve_release("trim", false), std::string("trim"));
    CHECK_EQ(mem::resolve_release("off", true), std::string("off"));
    CHECK(mem::ram_is_shared(""));                                         // no backend named: reims-ctl's shared section
    CHECK(mem::ram_is_shared("extra_args = \"-object memory-backend-file,id=ram,share=on\""));
    CHECK(!mem::ram_is_shared("extra_args = \"-object memory-backend-ram,id=ram,share=off\""));
    CHECK(mem::release_mode(mem::resolve_release("auto", true)) == WSMBUS_BAL_MODE_TRIM_RESET);
}

// off_reason: wsmd's own "off" is kept in memory.json, says OFF to the Mac, and ends when the user chooses again.
static void test_off_reason() {
    mem::Settings s;
    s.release = "off";
    s.off_reason = "the WSM bus did not open in 5 minutes";
    const std::string js = mem::settings_json(s);
    CHECK(js.find("\"off_reason\":\"the WSM bus did not open in 5 minutes\"") != std::string::npos);
    mem::Settings back;
    CHECK_EQ(mem::merge_settings(back, js), std::string());              // memory.json round trip keeps it
    CHECK_EQ(back.off_reason, s.off_reason);
    CHECK_EQ(back.release, std::string("off"));
    CHECK(mem::make_host(back, 16384, 8000, 0, 0).flags & WSMBUS_MEMF_HOST_OFF);   // macOS gets everything back now
    CHECK_EQ(mem::merge_settings(back, "{\"limit_mib\":4096}"), std::string());  // not a choice about release
    CHECK_EQ(back.off_reason, s.off_reason);
    CHECK_EQ(mem::merge_settings(back, "{\"release\":\"auto\"}"), std::string());
    CHECK(back.off_reason.empty());
    CHECK(!(mem::make_host(back, 16384, 8000, 0, 0).flags & WSMBUS_MEMF_HOST_OFF));
    CHECK(mem::settings_json(back).find("off_reason") == std::string::npos);
    back.off_reason = "x";
    CHECK_EQ(mem::merge_settings(back, "{\"adaptive\":true}"), std::string());
    CHECK(back.off_reason.empty());
    CHECK(!mem::merge_settings(back, "{\"off_reason\":7}").empty());
}

// The release guard: a balloon error in QEMU's log, or a bus that never opened, turns release off.
static void test_release_guard() {
    mem::GuardInput in;
    in.started_release = "trim-reset";
    in.qemu_running = true;
    CHECK_EQ(mem::release_guard(in), std::string());
    in.running_ms = mem::kBusNeverOpenMs - 1;
    CHECK_EQ(mem::release_guard(in), std::string());
    in.running_ms = mem::kBusNeverOpenMs;
    CHECK_EQ(mem::release_guard(in), std::string("the WSM bus did not open in 5 minutes"));
    in.bus_ever_open = true;                                               // it opened once: a later close is a stop
    CHECK_EQ(mem::release_guard(in), std::string());
    in.new_log = "qemu: wsm-bus-pci: cannot give the guest its RAM back (out of commit): 1455\n";
    CHECK_EQ(mem::release_guard(in), std::string("QEMU could not give macOS its RAM back (Windows is out of commit)"));
    in = {};
    in.started_release = "trim-reset";
    in.new_log = "qemu-system-x86_64: -device wsm-bus-pci,name=wsm-default,balloon=trim-reset: wsm-bus-pci: balloon= must be off, discard\n";
    CHECK_EQ(mem::release_guard(in), std::string("QEMU refused balloon=trim-reset (an older QEMU?)"));
    in.new_log = "wsm-bus-pci: guest RAM is a shared section (share=on); balloon=discard is for private RAM, using trim\n";
    CHECK_EQ(mem::release_guard(in), std::string());                     // a warning, not an error
    in.started_release = "off";
    in.new_log = "wsm-bus-pci: cannot give the guest its RAM back (out of commit): 1455";
    CHECK_EQ(mem::release_guard(in), std::string());                     // nothing to guard
    in.started_release = "";
    in.qemu_running = true;
    in.running_ms = 3600000;
    CHECK_EQ(mem::release_guard(in), std::string());                     // no wsm-bus-pci in this QEMU
}

static mem::HostSample sample(uint64_t t_s, uint64_t released, uint64_t ws, uint64_t avail, uint64_t commit = 20000) {
    mem::HostSample h;
    h.t_ms = t_s * 1000;
    h.released_mib = released;
    h.qemu_ws_mib = ws;
    h.qemu_private_mib = 700;
    h.pc_avail_mib = avail;
    h.pc_commit_mib = commit;
    return h;
}

// The before/after check: QEMU's working set must fall by what the Mac gave back.
static void test_release_check() {
    mem::ReleaseCheck c;
    CHECK_EQ(c.verdict(), std::string("idle"));
    CHECK_EQ(c.json(), std::string("{\"verdict\":\"idle\"}"));
    c.add(sample(0, 0, 8000, 4000));
    c.add(sample(1, 64, 7940, 4060));
    CHECK_EQ(c.verdict(), std::string("idle"));            // under 128 MiB: nothing to judge
    c.add(sample(2, 2048, 6000, 6000));
    CHECK_EQ(c.verdict(), std::string("measuring"));       // just moved
    c.add(sample(8, 2048, 6050, 5990));
    CHECK_EQ(c.verdict(), std::string("returned"));        // 1950 of 2048 MiB left QEMU's working set
    CHECK_EQ(c.ratio_pct(), 95);
    std::string js = c.json();
    CHECK(js.find("\"given_mib\":2048") != std::string::npos);
    CHECK(js.find("\"qemu_ws_drop_mib\":1950") != std::string::npos);
    CHECK(js.find("\"pc_avail_gain_mib\":1990") != std::string::npos);
    CHECK(js.find("\"pc_commit_drop_mib\":0") != std::string::npos);    // trim keeps the section's commit
    CHECK(js.find("\"baseline_age_s\":8") != std::string::npos);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(js, v) && v.is_obj());

    // a deflate (or a VM restart: the count starts at 0 again) takes a new baseline
    c.add(sample(9, 1024, 7000, 5000));
    CHECK_EQ(c.verdict(), std::string("idle"));
    c.add(sample(10, 3072, 7000, 5000));                    // 2 GiB given, the working set did not move: balloon=off
    c.add(sample(20, 3072, 6990, 5000));
    CHECK_EQ(c.verdict(), std::string("kept"));
    CHECK_EQ(c.ratio_pct(), 0);
    c.add(sample(21, 0, 9000, 3000));
    c.add(sample(22, 1000, 8700, 3300));
    c.add(sample(30, 1000, 8700, 3300));
    CHECK_EQ(c.verdict(), std::string("partly"));          // 300 of 1000
    c.reset();
    CHECK_EQ(c.verdict(), std::string("idle"));
}

// The Mac stopped reporting (a stall): Windows trims QEMU's working set toward the last known use, in steps, never
// below use + headroom + QEMU's overhead, only while adaptive memory was steering; a fresh report ends it.
static void test_stale_trim() {
    mem::StaleTrim t;
    mem::StaleInput in;
    in.have_guest = true;
    in.g.flags = WSMBUS_MEMF_ACTIVE;
    in.g.used_mib = 3983;          // the real Mac after Xcode: 4 GB used, allowed 9 GB, QEMU at 10.9 GB
    in.g.headroom_mib = 1024;
    in.g.allowance_mib = 9216;
    in.qemu_ws_mib = 10900;
    in.t_ms = 1000;
    CHECK_EQ(t.step(in), 0u);      // fresh: learns (overhead 10900 - 9216 = 1684 MiB)
    CHECK_EQ(t.floor_mib(), 3983u + 1024u + 1684u);
    in.age_ms = 10000;
    in.t_ms = 11000;
    CHECK_EQ(t.step(in), 0u);      // not yet: 15 s
    in.age_ms = 16000;
    in.t_ms = 17000;
    CHECK_EQ(t.step(in), 10900u - 1024u);   // one step
    in.qemu_ws_mib = 9876;
    in.t_ms = 19000;
    CHECK_EQ(t.step(in), 0u);      // one per 5 s
    in.t_ms = 22000;
    CHECK_EQ(t.step(in), 9876u - 1024u);
    in.qemu_ws_mib = 7000;
    in.t_ms = 27000;
    CHECK_EQ(t.step(in), t.floor_mib());    // the last step stops at the floor
    in.qemu_ws_mib = t.floor_mib() + 100;
    in.t_ms = 40000;
    CHECK_EQ(t.step(in), 0u);      // within the margin: done
    CHECK_EQ(t.trims(), 3u);
    std::string js = t.json();
    CHECK(js.find("\"stale\":true") != std::string::npos);
    CHECK(js.find("\"trims\":3") != std::string::npos);
    CHECK(js.find("\"last_to_mib\":6691") != std::string::npos);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(js, v) && v.is_obj());

    // a fresh report again: the balloon steers, no trims
    in.age_ms = 0;
    in.qemu_ws_mib = 12000;
    in.t_ms = 50000;
    CHECK_EQ(t.step(in), 0u);
    CHECK(t.json().find("\"stale\":false") != std::string::npos);

    // the overhead is never taken as less than 512 MiB (QEMU itself, the GPU's buffers)
    in.qemu_ws_mib = 9300;
    CHECK_EQ(t.step(in), 0u);
    CHECK_EQ(t.floor_mib(), 3983u + 1024u + 512u);

    // adaptive memory was not steering (off, or wsm-memd tripped): Windows leaves QEMU alone
    mem::StaleTrim off;
    in.g.flags = 0;
    in.age_ms = 0;
    CHECK_EQ(off.step(in), 0u);
    in.age_ms = 60000;
    in.t_ms = 100000;
    CHECK_EQ(off.step(in), 0u);

    // Windows refused the trim (no quota right): no more tries until a fresh report
    mem::StaleTrim r;
    in.g.flags = WSMBUS_MEMF_ACTIVE;
    in.age_ms = 0;
    in.qemu_ws_mib = 10900;
    r.step(in);
    in.age_ms = 20000;
    in.t_ms = 200000;
    CHECK(r.step(in) != 0u);
    r.applied(false);
    in.t_ms = 210000;
    CHECK_EQ(r.step(in), 0u);
    CHECK(r.json().find("\"failed\":1") != std::string::npos);

    // no report at all, or QEMU not readable: nothing
    mem::StaleTrim n;
    in.have_guest = false;
    CHECK_EQ(n.step(in), 0u);
    in.have_guest = true;
    in.qemu_ws_mib = 0;
    CHECK_EQ(n.step(in), 0u);

    // the report carries the free-page hints and the stale-trim state
    wsmbus_mem_guest g{};
    g.hinted_mib = 2048;
    mem::Settings s;
    js = mem::state_json(true, g, 0, mem::make_host(s, 32768, 20000, 0, 0), "", "", t.json());
    CHECK(js.find("\"hinted_mib\":2048") != std::string::npos);
    CHECK(js.find("\"stale_trim\":{\"stale\":false") != std::string::npos);
    CHECK(wsm::runtime::mj::parse(js, v) && v.is_obj());
}

int main() {
    test_settings();
    test_blocks();
    test_host_low();
    test_choose_qemu_pid();
    test_recover_started_release();
    test_no_torn_reads();
    test_freshness_and_json();
    test_release_setting();
    test_release_auto();
    test_off_reason();
    test_release_guard();
    test_release_check();
    test_stale_trim();
    return finish("wsm_meminfo_tests");
}
