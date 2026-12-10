// wsm_device_settings_tests.cpp - the virtual-device settings (wsm/devices/device_settings.hpp): JSON round trip,
// partial updates, validation, and the QEMU arguments (never a device this QEMU lacks).
#include <string>

#include "wsm/devices/device_settings.hpp"
#include "test_util.hpp"

using namespace wsm::devices;

static const std::string kHelp =
    "Controller/Bridge/Hub devices:\nname \"pci-bridge\", bus PCI, desc \"Standard PCI Bridge\"\n"
    "name \"wsm-bus-pci\", bus PCI, desc \"WSM bus\"\nname \"wsm-uvc\", bus usb-bus, desc \"WSM Camera\"\n";

int main() {
    DeviceSettings s;
    CHECK(!s.bus_needed());
    CHECK(qemu_args(s, "wsm-default", kHelp, true).empty());          // default: nothing added to QEMU
    CHECK(args_match("extra = \"-vnc 127.0.0.1:15\"", ""));

    // Partial updates merge; the round trip is stable.
    CHECK(merge_json(s, R"J({"audio":{"enabled":true,"input":"Headset Microphone (Jabra)"}})J").empty());
    CHECK(s.audio.enabled && s.audio.input == "Headset Microphone (Jabra)" && s.audio.output == "default");
    CHECK(merge_json(s, R"({"input":{"enabled":true,"rules":[{"match":"gamepad","forward":"always"},{"match":"046d:c52b","forward":"off"}]}})").empty());
    CHECK(s.input.enabled && s.input.rules.size() == 2 && s.input.rules[1].forward == input::Forward::Never);
    DeviceSettings back;
    CHECK(merge_json(back, to_json(s)).empty());
    CHECK(to_json(back) == to_json(s));

    // Problems leave the settings unchanged.
    const std::string before = to_json(s);
    CHECK(merge_json(s, R"({"audio":{"enabled":"yes"}})") == "audio.enabled must be true or false");
    CHECK(!merge_json(s, R"({"audio":{"output":"off"}})").empty());
    CHECK(!merge_json(s, R"({"camera":{"mode":"usb"}})").empty());
    CHECK(!merge_json(s, R"({"camera":{"transfer":"fast"}})").empty());
    CHECK(!merge_json(s, R"({"input":{"rules":[{"match":"joystick","forward":"always"}]}})").empty());
    CHECK(!merge_json(s, R"({"input":{"rules":[{"match":"mouse","forward":"sometimes"}]}})").empty());
    CHECK(merge_json(s, R"({"speakers":true})") == "unknown key speakers");
    CHECK(merge_json(s, R"({"usb_remember":[{"device":"x","choice":"mac"}]})").empty());   // the USB manager's part
    CHECK(merge_json(s, "[1]") == "expected a JSON object");
    CHECK(merge_json(s, R"({"audio":{"enabled":false},"camera":{"mode":"nope"}})") != "");   // all or nothing
    CHECK(to_json(s) == before);

    // QEMU args: the bus for audio/input; the UVC camera only with its mailbox; nothing QEMU does not know.
    std::vector<std::string> skipped;
    CHECK(qemu_args(s, "wsm-default", kHelp, false, &skipped) == "-device wsm-bus-pci,name=wsm-default,balloon=off");
    CHECK(merge_json(s, R"({"camera":{"mode":"uvc","transfer":"bulk"}})").empty());
    std::string a = qemu_args(s, "wsm-default", kHelp, true);
    CHECK(a == "-device wsm-bus-pci,name=wsm-default,balloon=off -device wsm-uvc,bus=xhci.0,name=wsm-default,transfer=bulk");
    skipped.clear();
    CHECK(qemu_args(s, "wsm-default", kHelp, false, &skipped) == "-device wsm-bus-pci,name=wsm-default,balloon=off");
    CHECK(skipped.size() == 1 && skipped[0].find("mailbox") != std::string::npos);
    skipped.clear();
    CHECK(qemu_args(s, "wsm-default", "name \"virtio-net-pci\", bus PCI\n", true, &skipped).empty());   // stock QEMU
    CHECK_EQ(skipped.size(), size_t{2});
    CHECK(!device_help_has(kHelp, "wsm-bus"));                         // whole names only

    // Adaptive memory's host half: the mode reaches vm.toml, and turns the bus on by itself.
    DeviceSettings none;
    CHECK(qemu_args(none, "wsm-default", kHelp, false).empty());
    CHECK(qemu_args(none, "wsm-default", kHelp, false, nullptr, "trim") == "-device wsm-bus-pci,name=wsm-default,balloon=trim");
    CHECK(qemu_args(none, "wsm-default", kHelp, false, nullptr, "off").empty());
    const std::string trim_toml = "extra = \"-vnc " + qemu_args(none, "wsm-default", kHelp, false, nullptr, "trim") + "\"";
    CHECK(!args_match(trim_toml, "-device wsm-bus-pci,name=wsm-default,balloon=off"));   // a mode change rewrites vm.toml
    CHECK(args_match(trim_toml, "-device wsm-bus-pci,name=wsm-default,balloon=trim"));

    // Detecting a stale vm.toml.
    const std::string toml = "extra = \"-vnc 127.0.0.1:15 " + a + "\"";
    CHECK(args_match(toml, a));
    CHECK(!args_match(toml, "-device wsm-bus-pci,name=wsm-default,balloon=off"));
    CHECK(!args_match("extra = \"-vnc\"", a));
    CHECK(!args_match(toml, ""));
    // reims-ctl stores each argument as its own quoted string; the joined text is never in vm.toml.
    CHECK(args_match("extra = [\"-vnc\", \"127.0.0.1:15\", \"-device\", \"wsm-bus-pci,name=wsm-default,balloon=trim\"]", "-device wsm-bus-pci,name=wsm-default,balloon=trim"));
    CHECK(!args_match("extra = [\"-vnc\", \"-device\", \"wsm-bus-pci,name=wsm-default,balloon=off\"]", "-device wsm-bus-pci,name=wsm-default,balloon=trim"));

    CHECK(pick_by_name("default", {"Speakers"}).empty());
    CHECK(pick_by_name("speakers (realtek)", {"Headphones", "Speakers (Realtek)"}) == "Speakers (Realtek)");
    CHECK(pick_by_name("Gone", {"Speakers"}).empty());
    std::map<std::string, usb::Choice> m = {{"0a5c:21e8@1-3", usb::Choice::Mac}, {"x", usb::Choice::Ask}};
    CHECK(usb_remember_json(m) == R"([{"device":"0a5c:21e8@1-3","choice":"mac"}])");
    return finish("wsm_device_settings_tests");
}
