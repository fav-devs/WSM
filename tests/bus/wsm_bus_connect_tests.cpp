// Tests for how wsmd finds the host side of the WSM bus (src/wsm-runtime/include/wsm/bus/bus_connect.hpp): the device name
// in the VM's arguments, the object names tried, when the bus thread runs, the retry pace and the reason it is not open.
// The real Mac reported bus_open:false with a working guest; each of these was a way to get there.
#include "test_util.hpp"
#include "wsm/bus/bus_connect.hpp"

using namespace wsm::bus;

static void test_device_name() {
    // reims-ctl keeps each extra argument as its own quoted string
    const std::string toml =
        "name = \"wsm-default\"\nextra_args = [\"-vnc\", \"127.0.0.1:15,display=gfx\", \"-device\", "
        "\"wsm-bus-pci,name=wsm-default,balloon=trim-reset\", \"-device\", \"wsm-fs-pci,share=home\"]\n";
    CHECK_EQ(connect::device_name(toml), std::string("wsm-default"));
    CHECK_EQ(connect::device_name("-device wsm-bus-pci,balloon=trim,name=wsm-clone-amdtest -m 8G"), std::string("wsm-clone-amdtest"));
    CHECK_EQ(connect::device_name("'-device' 'wsm-bus-pci,size=64,name=x.y_z'"), std::string("x.y_z"));
    CHECK_EQ(connect::device_name("-device wsm-fs-pci,share=home"), std::string());
    CHECK_EQ(connect::device_name("-device wsm-bus-pci,balloon=off"), std::string());          // no name=: QEMU refuses it anyway
    CHECK_EQ(connect::device_name("wsm-bus-pci-legacy,name=no -device wsm-bus-pci,name=yes"), std::string("yes"));
    CHECK_EQ(connect::device_name("-device wsm-bus-pci,name="), std::string());
    CHECK_EQ(connect::device_name(""), std::string());
}

static void test_object_bases() {
    auto v = connect::object_bases("wsm-default", 1, 1);
    CHECK_EQ(v.size(), static_cast<std::size_t>(1));
    CHECK_EQ(v[0], std::string("Local\\WSM.Bus.wsm-default."));
    v = connect::object_bases("wsm-default", 0, 2);   // wsmd in session 0, QEMU in the desktop's session 2
    CHECK_EQ(v.size(), static_cast<std::size_t>(2));
    CHECK_EQ(v[1], std::string("Session\\2\\WSM.Bus.wsm-default."));
    CHECK_EQ(connect::object_bases("n", 1, connect::kNoSession).size(), static_cast<std::size_t>(1));
    CHECK_EQ(connect::object_bases("n", connect::kNoSession, 3).size(), static_cast<std::size_t>(1));
}

static void test_thread_wanted() {
    CHECK(!connect::thread_wanted(false, "off", false));
    CHECK(connect::thread_wanted(true, "off", false));
    CHECK(connect::thread_wanted(false, "trim-reset", false));
    CHECK(connect::thread_wanted(false, "off", true));   // the device is in vm.toml although wsmd's settings did not put it there
    CHECK(!connect::thread_wanted(false, "", false));
}

static void test_retry_delay() {
    CHECK_EQ(connect::retry_delay_ms(0, false), 1000u);
    CHECK_EQ(connect::retry_delay_ms(59, false), 1000u);
    CHECK_EQ(connect::retry_delay_ms(60, false), 5000u);
    CHECK_EQ(connect::retry_delay_ms(100000, false), 5000u);   // never gives up
    CHECK_EQ(connect::retry_delay_ms(0, true), 5000u);
}

static bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

static void test_problem() {
    connect::State s;
    CHECK(has(connect::problem(s), "not watching"));
    s.phase = connect::Phase::Opening;
    s.name = "wsm-default";
    s.object = "Local\\WSM.Bus.wsm-default.shm";
    s.error = 2;
    CHECK(has(connect::problem(s), "QEMU is not running"));
    s.qemu_pid = 4242;
    s.own_session = 0;
    s.qemu_session = 2;
    CHECK(has(connect::problem(s), "QEMU runs in Windows session 2, wsmd in session 0"));
    s.qemu_session = 0;
    CHECK(has(connect::problem(s), "none in the VM's arguments"));
    s.name_from_args = true;
    CHECK(has(connect::problem(s), "no wsm-bus-pci under that name"));
    s.error = 5;
    CHECK(has(connect::problem(s), "access denied"));
    s.error = 1450;
    CHECK(has(connect::problem(s), "Windows error 1450"));
    s.phase = connect::Phase::AttachFailed;
    CHECK(has(connect::problem(s), "too small or unreadable"));
    s.phase = connect::Phase::Open;
    CHECK_EQ(connect::problem(s), std::string());

    s.phase = connect::Phase::Opening;
    s.error = 2;
    s.tries = 7;
    s.qemu_session = connect::kNoSession;
    const std::string js = connect::state_json(s);
    CHECK(has(js, "\"phase\":\"opening\""));
    CHECK(has(js, "\"name\":\"wsm-default\""));
    CHECK(has(js, "\"object\":\"Local\\\\WSM.Bus.wsm-default.shm\""));
    CHECK(has(js, "\"tries\":7"));
    CHECK(has(js, "\"qemu_session\":null"));
    CHECK(has(js, "\"wsmd_session\":0"));
    CHECK(has(js, "\"problem\":\"Local"));
}

int main() {
    test_device_name();
    test_object_bases();
    test_thread_wanted();
    test_retry_delay();
    test_problem();
    return finish("wsm_bus_connect_tests");
}
