// wsm_usb_dedicated_tests.cpp - the "give a USB device to the Mac" flow (wsm/devices/usb/dedicated.hpp): roles,
// guard rails, the Windows -> Detaching -> Mac -> Returning -> Windows state machine, remembered choices, automatic
// give/return, and the JSON API, against a fake backend. Runs on Linux (tests/bus/run.sh) and in the CMake build.
#include <string>
#include <vector>

#include "wsm/devices/usb/dedicated.hpp"
#include "test_util.hpp"

using namespace wsm::devices::usb;

struct FakeBackend : UsbBackend {
    std::vector<UsbDev> devs;
    HostFacts f{2, 2, true};
    bool running = true;
    bool fail_attach = false, fail_detach = false;
    int attaches = 0, detaches = 0;
    DedicatedUsb* mgr = nullptr;
    std::string seen_during;   // owner state observed while QEMU works
    std::function<void()> during;

    std::vector<UsbDev> enumerate() override { return devs; }
    HostFacts facts() override { return f; }
    bool vm_running() override { return running; }
    void observe(const UsbDev& d) {
        if (!mgr) return;
        for (const auto& v : mgr->devices())
            if (v.dev.vid == d.vid && v.dev.pid == d.pid) seen_during = owner_name(v.owner);
        if (during) during();
    }
    bool attach(const UsbDev& d, std::string& err) override {
        attaches++;
        observe(d);
        if (fail_attach) err = "LIBUSB_ERROR_ACCESS";
        return !fail_attach;
    }
    bool detach(const UsbDev& d, std::string&) override {
        detaches++;
        observe(d);
        return !fail_detach;
    }
};

static UsbDev dongle() {
    UsbDev d;
    d.vid = 0x0A5C, d.pid = 0x21E8, d.bus = 1, d.address = 7, d.port = "1-3", d.name = "BCM20702A0";
    d.dev_class = 0xE0;
    d.ifaces = {{0xE0, 0x01, 0x01}, {0xFE, 0x01, 0x01}};
    return d;
}
static UsbDev keyboard() {
    UsbDev d;
    d.vid = 0x046D, d.pid = 0xC31C, d.port = "1-4", d.name = "USB Keyboard";
    d.ifaces = {{0x03, 0x01, 0x01}, {0x03, 0x00, 0x00}};
    return d;
}

static void test_roles_and_rails() {
    UsbDev d = dongle();
    CHECK(roles(d) & RoleBluetooth);
    CHECK(device_key(d) == "0a5c:21e8@1-3");
    d.serial = "5CF3709B1234";
    CHECK(device_key(d) == "0a5c:21e8/5CF3709B1234");
    CHECK(worst(guard_rails(dongle(), {2, 2, true})) == Level::Info);
    UsbDev intel = dongle();
    intel.vid = 0x8087;
    bool bt = false;
    for (auto& w : guard_rails(intel, {2, 2, true})) bt |= w.code == "bt-driver";
    CHECK(bt);
    CHECK(worst(guard_rails(keyboard(), {1, 2, true})) == Level::Confirm);   // only keyboard
    CHECK(worst(guard_rails(keyboard(), {2, 2, true})) == Level::Info);      // a laptop keyboard remains
    UsbDev hub;
    hub.dev_class = 0x09;
    CHECK(worst(guard_rails(hub, {2, 2, true})) == Level::Refuse);
    UsbDev disk;
    disk.ifaces = {{0x08, 0x06, 0x50}};
    CHECK(worst(guard_rails(disk, {2, 2, true})) == Level::Confirm);
    disk.holds_wsm_storage = true;
    CHECK(worst(guard_rails(disk, {2, 2, true})) == Level::Refuse);
    CHECK(worst(guard_rails(dongle(), {2, 2, false})) == Level::Refuse);    // no UsbDk / WinUSB
    UsbDev headset;
    headset.ifaces = {{0x01, 0x01, 0x00}, {0x01, 0x02, 0x00}};
    headset.default_audio = true;
    CHECK(worst(guard_rails(headset, {2, 2, true})) == Level::Confirm);
    auto names = role_names(roles(headset));
    CHECK(names.size() == 1 && names[0] == "audio");
}

static void test_state_machine() {
    FakeBackend b;
    b.devs = {dongle(), keyboard()};
    DedicatedUsb m(b);
    b.mgr = &m;
    m.refresh();
    const std::string bt = device_key(dongle()), kb = device_key(keyboard());
    CHECK_EQ(m.give(bt, false), 409);                  // macOS not running
    m.vm_state(true);
    CHECK_EQ(m.give(bt, false), 0);
    CHECK(b.seen_during == "detaching");
    CHECK_EQ(m.give(bt, false), 409);                  // already the Mac's
    auto owner = [&](const std::string& k) {
        for (auto& v : m.devices())
            if (v.key == k) return std::string(owner_name(v.owner));
        return std::string("none");
    };
    CHECK(owner(bt) == "mac");
    CHECK_EQ(m.give_back(bt), 0);
    CHECK(b.seen_during == "returning");
    CHECK(owner(bt) == "windows");
    CHECK_EQ(m.give_back(bt), 409);
    // Failure keeps the device where it was, with a message.
    b.fail_attach = true;
    CHECK_EQ(m.give(bt, false), 502);
    CHECK(owner(bt) == "windows");
    for (auto& v : m.devices())
        if (v.key == bt) CHECK(v.error == "LIBUSB_ERROR_ACCESS");
    b.fail_attach = false;
    CHECK_EQ(m.give(bt, false), 0);
    b.fail_detach = true;
    CHECK_EQ(m.give_back(bt), 502);
    CHECK(owner(bt) == "mac");
    b.fail_detach = false;
    // macOS stops: everything is Windows' again without a QEMU call.
    int d0 = b.detaches;
    m.vm_state(false);
    CHECK(owner(bt) == "windows" && b.detaches == d0);
    // Guard rails: the only keyboard needs force, and is never given automatically.
    m.vm_state(true);
    b.f.keyboards = 1;
    m.refresh();
    CHECK_EQ(m.give(kb, false), 412);
    CHECK_EQ(m.give(kb, true), 0);
    CHECK_EQ(m.give_back(kb), 0);
    CHECK_EQ(m.give("ffff:ffff", true), 404);
    // macOS stops in the middle of an attach: the device ends up Windows'.
    b.during = [&] { m.vm_state(false); };
    CHECK_EQ(m.give(bt, false), 409);
    b.during = nullptr;
    CHECK(owner(bt) == "windows");
}

static void test_remembered_choices() {
    FakeBackend b;
    b.devs = {dongle()};
    std::string saved;
    DedicatedUsb m(b, {}, [&](const std::string& j) { saved = j; });
    b.mgr = &m;
    const std::string bt = device_key(dongle());
    m.refresh();
    m.set_choice(bt, Choice::Mac);
    CHECK(saved == "{\"0a5c:21e8@1-3\":\"mac\"}");
    // macOS starts: given automatically.
    m.vm_state(true);
    CHECK_EQ(b.attaches, 1);
    for (auto& v : m.devices()) CHECK(v.owner == Owner::Mac && v.automatic);
    // Unplugged while the Mac has it: forgotten, its QEMU device removed. Plugged back: given again.
    b.devs.clear();
    m.refresh();
    CHECK(m.devices().empty() && b.detaches == 1);
    b.devs = {dongle()};
    m.refresh();
    CHECK_EQ(b.attaches, 2);
    // The choices survive a restart of wsmd.
    auto loaded = load_choices(saved);
    CHECK(loaded.size() == 1 && loaded[bt] == Choice::Mac);
    CHECK(load_choices("not json").empty());
    CHECK(load_choices(R"({"a":"maybe","b":"windows"})").size() == 1);
    m.set_choice(bt, Choice::Ask);
    CHECK(saved == "{}");
    // An automatic give never passes a Confirm-level warning.
    FakeBackend b2;
    b2.devs = {keyboard()};
    b2.f.keyboards = 1;
    DedicatedUsb m2(b2, {{device_key(keyboard()), Choice::Mac}});
    m2.refresh();
    m2.vm_state(true);
    CHECK_EQ(b2.attaches, 0);
    for (auto& v : m2.devices()) CHECK(v.owner == Owner::Windows && !v.error.empty());
}

static void test_api() {
    FakeBackend b;
    b.devs = {dongle(), keyboard()};
    b.f.keyboards = 1;
    DedicatedUsb m(b);
    m.vm_state(true);
    auto [st, body] = m.handle("GET", "/api/devices/usb", "");
    CHECK_EQ(st, 200);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(body, v) && v.boolean("vm_running", false));
    CHECK(v.get("devices") && v.get("devices")->a.size() == 2);
    bool found_rail = false;
    for (auto& d : v.get("devices")->a)
        if (d.str("id") == "046d:c31c")
            for (auto& w : d.get("warnings")->a) found_rail |= w.str("code") == "only-keyboard" && w.str("level") == "confirm";
    CHECK(found_rail);
    const std::string kb = device_key(keyboard());
    auto r = m.handle("POST", "/api/devices/usb/give", "{\"key\":\"" + kb + "\"}");
    CHECK(r.first == 412 && r.second.find("\"needs_confirmation\":true") != std::string::npos);
    r = m.handle("POST", "/api/devices/usb/give", "{\"key\":\"" + kb + "\",\"force\":true}");
    CHECK_EQ(r.first, 200);
    r = m.handle("POST", "/api/devices/usb/return", "{\"key\":\"" + kb + "\"}");
    CHECK_EQ(r.first, 200);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/choice", "{\"key\":\"" + kb + "\",\"choice\":\"windows\"}").first, 200);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/choice", "{\"key\":\"" + kb + "\",\"choice\":\"often\"}").first, 400);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/give", "{}").first, 400);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/give", "nonsense").first, 400);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/give", "{\"key\":\"nope\"}").first, 404);
    CHECK_EQ(m.handle("PUT", "/api/devices/usb/give", "{}").first, 405);
    CHECK_EQ(m.handle("POST", "/api/devices/usb/other", "{\"key\":\"x\"}").first, 404);
}

int main() {
    test_roles_and_rails();
    test_state_machine();
    test_remembered_choices();
    test_api();
    return finish("wsm_usb_dedicated_tests");
}
