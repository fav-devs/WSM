// wsm_device_settings_tests.cpp - the virtual-device settings (wsm/devices/device_settings.hpp): JSON round trip,
// partial updates, validation, and the QEMU arguments (never a device this QEMU lacks).
#include <algorithm>
#include <string>

#include "wsm/devices/device_settings.hpp"
#include "wsm/devices/link_lifetime.hpp"
#include "wsm/extra_args_merge.hpp"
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

    // Bluetooth (wsm-bt): off by default; added only with its link and in a QEMU that has the device; no bus needed.
    {
        DeviceSettings b;
        CHECK(b.bluetooth.mode == "off" && b.bluetooth.identity == "bcm20702");
        CHECK(merge_json(b, R"({"bluetooth":{"mode":"virtual"}})").empty());
        CHECK(!b.bus_needed());
        const std::string help_bt = kHelp + "name \"wsm-bt\", bus usb-bus, desc \"WSM Bluetooth\"\n";
        std::vector<std::string> sk;
        CHECK(qemu_args(b, "wsm-default", kHelp, false, &sk, "off", true).empty());   // QEMU without wsm-bt
        CHECK(sk.size() == 1 && sk[0].find("wsm-bt") == 0);
        sk.clear();
        CHECK(qemu_args(b, "wsm-default", help_bt, false, &sk, "off", false).empty());   // no link
        CHECK_EQ(sk.size(), size_t{1});
        const std::string bt = qemu_args(b, "wsm-default", help_bt, false, nullptr, "off", true);
        CHECK(bt == "-device wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702");
        CHECK(!args_match("extra = [\"-vnc\"]", bt));
        CHECK(args_match("extra = [\"-device\", \"wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702\"]", bt));
        CHECK(!args_match("extra = [\"-device\", \"wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702\"]", ""));   // turned off
        CHECK(wsm::runtime::xargs::is_owned("-device", "wsm-bt,bus=xhci.0,name=wsm-default,identity=generic"));
        CHECK(merge_json(b, R"({"bluetooth":{"identity":"generic"}})").empty());
        CHECK(qemu_args(b, "wsm-default", help_bt, false, nullptr, "off", true).find("identity=generic") != std::string::npos);
        DeviceSettings back;
        CHECK(merge_json(back, to_json(b)).empty());
        CHECK(back.bluetooth.mode == "virtual" && back.bluetooth.identity == "generic");
        CHECK(!merge_json(b, R"({"bluetooth":{"mode":"passthrough"}})").empty());
        CHECK(!merge_json(b, R"({"bluetooth":{"identity":"csr"}})").empty());
        // identities and layouts to try when macOS does not take the dongle (docs/virtual-devices.md)
        for (const char* id : {"apple", "intel", "bcm20702"}) {
            const std::string set_id = std::string(R"({"bluetooth":{"identity":")") + id + "\"}}";   // outside CHECK: MSVC cannot stringize it
            CHECK(merge_json(b, set_id).empty());
            CHECK(qemu_args(b, "wsm-default", help_bt, false, nullptr, "off", true) ==
                  std::string("-device wsm-bt,bus=xhci.0,name=wsm-default,identity=") + id);
        }
        CHECK(merge_json(b, R"({"bluetooth":{"layout":"broadcom"}})").empty());
        const std::string brcm = qemu_args(b, "wsm-default", help_bt, false, nullptr, "off", true);
        CHECK(brcm == "-device wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702,layout=broadcom");
        CHECK(!args_match("extra = [\"-device\", \"wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702\"]", brcm));
        DeviceSettings back2;
        CHECK(merge_json(back2, to_json(b)).empty());
        CHECK(back2.bluetooth.layout == "broadcom");
        CHECK(merge_json(b, R"({"bluetooth":{"layout":"composite"}})").empty());
        CHECK(merge_json(b, R"({"bluetooth":{"layout":""}})").empty());
        CHECK(b.bluetooth.layout.empty());
        CHECK(!merge_json(b, R"({"bluetooth":{"layout":"e0"}})").empty());
        // product: the USB product string (macOS's name for the dongle); empty = the identity's "Bluetooth USB Host Controller"
        CHECK(merge_json(b, R"({"bluetooth":{"layout":"","product":"BCM20702A0"}})").empty());
        CHECK(qemu_args(b, "wsm-default", help_bt, false, nullptr, "off", true) ==
              "-device wsm-bt,bus=xhci.0,name=wsm-default,identity=bcm20702,product=BCM20702A0");
        DeviceSettings back3;
        CHECK(merge_json(back3, to_json(b)).empty());
        CHECK(back3.bluetooth.product == "BCM20702A0");
        CHECK(!merge_json(b, R"({"bluetooth":{"product":"Bluetooth USB Host Controller"}})").empty());   // spaces split the argument
        CHECK(!merge_json(b, R"({"bluetooth":{"product":"a,b"}})").empty());
        CHECK(!merge_json(b, R"({"bluetooth":{"product":"0123456789012345678901234567890123"}})").empty());
        CHECK(merge_json(b, R"({"bluetooth":{"product":""}})").empty());
        CHECK(b.bluetooth.product.empty());
        CHECK(!merge_json(b, R"({"bluetooth":{"radio":"x"}})").empty());
        CHECK(!merge_json(b, R"({"bluetooth":true})").empty());
    }


    // vm.toml's extra_args is only partly WSM's: regenerating keeps every other argument (the wsm-fs-pci device above all).
    {
        namespace xa = wsm::runtime::xargs;
        const std::string fs = "wsm-fs-pci,dll=C:/q/wsmfuse.dll,root=*,attr-ms=5000,addr=0xb";
        auto wsm_args = [&](const std::string& balloon) {
            return "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M "
                   "-qmp 'unix:C:/v/wsm-ctl.sock,server=on,wait=off' -global reims-graphics-pci.resolution=2560x1440 "
                   "-device wsm-bus-pci,name=wsm-default,balloon=" + balloon;
        };
        const std::string toml =
            "name = \"wsm-default\"\ncpus = 4\nextra_args = [\n    \"-vnc\",\n    \"127.0.0.1:15,display=gfx\",\n"
            "    \"-qmp\",\n    \"unix:C:/mine/my.sock,server=on,wait=off\",\n"
            "    \"-device\",\n    \"" + fs + "\",\n"
            "    \"-device\",\n    \"wsm-bus-pci,name=wsm-default,balloon=off\",\n"
            "    \"-global\",\n    \"reims-graphics-pci.resolution=1920x1080\",\n    \"-snapshot\",\n    \"-name\",\n    \"it's a vm\",\n]\n[network]\nssh_port = 2222\n";
        const auto ex = xa::parse_toml_extra_args(toml);
        CHECK_EQ(ex.size(), size_t{13});
        CHECK(ex[5] == fs);
        CHECK(ex.back() == "it's a vm");

        // 1. user lines survive; WSM's own are replaced, not duplicated
        const std::string merged = xa::merge(wsm_args("trim"), ex);
        auto t = xa::split_args(merged);
        auto count = [&](const std::string& x) { return std::count(t.begin(), t.end(), x); };
        CHECK_EQ(count(fs), 1);
        CHECK_EQ(count("unix:C:/mine/my.sock,server=on,wait=off"), 1);   // the user's own -qmp stays
        CHECK_EQ(count("unix:C:/v/wsm-ctl.sock,server=on,wait=off"), 1);
        CHECK_EQ(count("-snapshot"), 1);
        CHECK_EQ(count("it's a vm"), 1);                                  // a quote in a value round trips
        CHECK_EQ(count("wsm-bus-pci,name=wsm-default,balloon=trim"), 1);
        CHECK_EQ(count("wsm-bus-pci,name=wsm-default,balloon=off"), 0);   // 4. a balloon change rewrites only the bus device
        CHECK_EQ(count("reims-graphics-pci.resolution=1920x1080"), 0);
        CHECK_EQ(count("reims-graphics-pci.resolution=2560x1440"), 1);
        CHECK_EQ(count("-vnc"), 1);

        // 2. idempotent: writing the result back as a TOML array and merging again changes nothing
        auto as_toml = [](const std::vector<std::string>& v) {
            std::string o = "extra_args = [\n";
            for (const auto& a : v) { std::string e; for (char c : a) { if (c == '"' || c == '\\') e += '\\'; e += c; } o += "    \"" + e + "\",\n"; }
            return o + "]\n";
        };
        const auto once = xa::split_args(merged);
        const auto reread = xa::parse_toml_extra_args(as_toml(once));
        CHECK(reread == once);
        CHECK(xa::merged_tokens(wsm_args("trim"), reread) == reread);
        CHECK(xa::merge(wsm_args("trim"), reread) == merged);

        // 4. a mode change touches only the bus device: every other token keeps its place
        auto t2 = xa::merged_tokens(wsm_args("discard"), reread);
        CHECK_EQ(t2.size(), reread.size());
        int diff = 0;
        for (size_t i = 0; i < t2.size(); i++) if (t2[i] != reread[i]) { diff++; CHECK(reread[i].find("balloon=trim") == 0 || reread[i].find("wsm-bus-pci") == 0); }
        CHECK_EQ(diff, 1);

        // 3. a vm.toml with the wsm-fs-pci line and nothing of WSM's gets WSM's part added, the line round trips
        const auto only_fs = xa::parse_toml_extra_args("extra_args = [\"-device\", \"" + fs + "\"]\n");
        CHECK_EQ(only_fs.size(), size_t{2});
        const auto t3 = xa::split_args(xa::merge(wsm_args("off"), only_fs));
        CHECK(t3.size() == xa::split_args(wsm_args("off")).size() + 2);
        CHECK(t3[t3.size() - 1] == fs && t3[t3.size() - 2] == "-device");
        // nothing to keep / no extra_args at all
        CHECK(xa::merge("-vnc 127.0.0.1:15,display=gfx", {}) == "-vnc 127.0.0.1:15,display=gfx");
        CHECK(xa::parse_toml_extra_args("name = \"x\"\n").empty());
        // the LAN card, mic card, payload stick and old wsm-in/cap sockets are WSM's; the canvas head-1 VNC too
        const std::vector<std::string> mine = {"-netdev", "dgram,id=lan0,local.port=1", "-device", "virtio-net-pci,netdev=lan0,id=lan0,addr=0x9",
            "-audiodev", "dsound,id=snd1", "-device", "virtio-sound-pci,id=audio1,audiodev=snd1,addr=0x8", "-drive", "if=none,id=wsmpayload,driver=vvfat",
            "-device", "usb-storage,bus=xhci.0,drive=wsmpayload", "-qmp", "unix:C:/v/wsm-in.sock,server=on,wait=off", "-device", "wsm-uvc,bus=xhci.0",
            "-global", "reims-graphics-pci.displays=2", "-vnc", "127.0.0.1:16,display=gfx,head=1",
            "-vnc", "127.0.0.1:17,display=gfx,head=2", "-vnc", "127.0.0.1:18,display=gfx,head=3",
            "-global", "reims-graphics-pci.resolution=2560x1440,2560x1440,1920x1080,1920x1080"};
        CHECK(xa::preserved_args(mine).empty());
        std::vector<std::string> unsafe;
        CHECK(xa::preserved_args({"-name", "a\"b"}, &unsafe).empty() && unsafe.size() == 1);
        // a single-string extra_args (older/hand-written file) reads too
        CHECK(xa::parse_toml_extra_args("extra_args = \"-vnc :1 -device " + fs + "\"\n").size() == 4);
    }

    CHECK(pick_by_name("default", {"Speakers"}).empty());
    CHECK(pick_by_name("speakers (realtek)", {"Headphones", "Speakers (Realtek)"}) == "Speakers (Realtek)");
    CHECK(pick_by_name("Gone", {"Speakers"}).empty());
    std::map<std::string, usb::Choice> m = {{"0a5c:21e8@1-3", usb::Choice::Mac}, {"x", usb::Choice::Ask}};
    CHECK(usb_remember_json(m) == R"([{"device":"0a5c:21e8@1-3","choice":"mac"}])");

    // How long the links made for a start live (link_lifetime.hpp). The bug it fixes: the first 2-second "not running"
    // tick after qemu_args() closed the Bluetooth link before QEMU opened it, and QEMU then refused to start.
    {
        LinkLifetime l;
        CHECK(!l.tick(false, 0));                        // nothing made: nothing to close
        l.armed(1000);
        for (uint64_t t = 1000; t < 1000 + LinkLifetime::kStartGraceMs; t += 2000) CHECK(!l.tick(false, t));   // QEMU starting
        CHECK(l.is_armed());
        CHECK(l.tick(false, 1000 + LinkLifetime::kStartGraceMs));   // QEMU never came: closed
        CHECK(!l.is_armed());
        CHECK(!l.tick(false, 1000 + LinkLifetime::kStartGraceMs + 2000));   // and only once
    }
    {
        LinkLifetime l;
        l.armed(0);
        CHECK(!l.tick(false, 2000));                     // the tick that used to close them
        CHECK(!l.tick(true, 9000));                      // QEMU runs
        CHECK(l.seen_running());
        CHECK(!l.tick(false, 400000));                   // stopped: the stop grace starts now, not at armed()
        CHECK(!l.tick(true, 405000));                    // back (reims-ctl's second attempt): kept
        CHECK(!l.tick(false, 500000));
        CHECK(!l.tick(false, 500000 + LinkLifetime::kStopGraceMs - 1));
        CHECK(l.tick(false, 500000 + LinkLifetime::kStopGraceMs));   // stopped for good: closed
        l.armed(600000);                                 // the next start
        CHECK(!l.seen_running());
        CHECK(!l.tick(false, 602000));
    }

    return finish("wsm_device_settings_tests");
}
