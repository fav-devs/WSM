// wsm_input_tests.cpp - host side of WSM's virtual input devices (wsm/devices/input/hid.hpp, policy.hpp): report
// descriptor validation, the synthesized keyboard/mouse/gamepad, Windows input -> HID reports, and the sharing policy.
// Runs on Linux (tests/bus/run.sh) and in the Windows CMake build.
#include <cstring>
#include <vector>

#include "wsm/devices/input/hid.hpp"
#include "wsm/devices/input/policy.hpp"
#include "test_util.hpp"

using namespace wsm::devices::input;

static void test_synthesized_descriptors() {
    auto k = parse_report_descriptor(keyboard_descriptor());
    CHECK(k.ok);
    CHECK(k.usage_page == 1 && k.usage == 6);
    CHECK_EQ(k.max_input_bytes, kKeyboardReport);
    CHECK_EQ(k.max_output_bytes, 1u);   // LEDs
    CHECK(!k.uses_report_ids);
    auto m = parse_report_descriptor(mouse_descriptor());
    CHECK(m.ok && m.usage_page == 1 && m.usage == 2);
    CHECK_EQ(m.max_input_bytes, kMouseReport);
    auto g = parse_report_descriptor(gamepad_descriptor());
    CHECK(g.ok && g.usage_page == 1 && g.usage == 5);
    CHECK_EQ(g.max_input_bytes, kGamepadReport);
    CHECK_EQ(g.max_output_bytes, 2u);   // rumble
    CHECK_EQ(g.max_feature_bytes, 0u);  // the kext does not bridge feature reports
}

static void test_descriptor_errors() {
    auto bad = [](std::vector<uint8_t> d) { return parse_report_descriptor(d); };
    CHECK(!bad({}).ok);
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01}).ok);                                   // collection not closed
    CHECK(!bad({0xC0}).ok);                                                                  // end without collection
    CHECK(!bad({0x75, 0x08, 0x95, 0x01, 0x81, 0x02}).ok);                                   // input outside a collection
    CHECK(!bad({0x05, 0x01, 0xA1, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xC0}).ok);      // application without usage
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xC0}).ok);   // ID 0
    // A report without an ID, then one with: invalid (IDs everywhere or nowhere).
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x85, 0x02, 0x81, 0x02, 0xC0}).ok);
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0x21, 0x95, 0x01, 0x81, 0x02, 0xC0}).ok);   // size 33 bits
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0x08, 0x95, 0x41, 0x81, 0x02, 0xC0}).ok);   // 65-byte input
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xB4, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xC0}).ok);   // pop w/o push
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xA4, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xC0}).ok);   // push w/o pop
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0x08, 0x95}).ok);                 // truncated item
    CHECK(!bad({0xFE, 0x00, 0x00}).ok);                                                     // long item
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0x08, 0x95, 0x01, 0x91, 0x02, 0xC0}).ok);   // no input report
    CHECK(!bad({0x05, 0x01, 0x09, 0x06, 0xA1, 0x02, 0xC0}).ok);                             // top level is not application
    auto e = bad({0xC0});
    CHECK(!e.error.empty());

    // Report IDs everywhere: sizes count the ID byte, the largest report wins; push/pop restores the size.
    std::vector<uint8_t> ids = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
                                0x85, 0x01, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
                                0xA4, 0x85, 0x02, 0x75, 0x08, 0x95, 0x03, 0x81, 0x00, 0xB4,
                                0x85, 0x03, 0x95, 0x02, 0x81, 0x00, 0xC0};
    auto r = parse_report_descriptor(ids);
    CHECK(r.ok);
    CHECK(r.uses_report_ids && r.usage_page == 0x0C && r.usage == 1);
    CHECK_EQ(r.max_input_bytes, 5u);   // ID 3: 2 x 16 bits after pop + ID byte
    // Extended (4-byte) usage carries its own page.
    std::vector<uint8_t> ext = {0x0B, 0x05, 0x00, 0x01, 0x00, 0xA1, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xC0};
    auto x = parse_report_descriptor(ext);
    CHECK(x.ok && x.usage_page == 1 && x.usage == 5);
}

static void test_announce() {
    std::string err;
    auto a = make_hid_announce(WSMBUS_HID_KIND_GAMEPAD, 0x045E, 0x028E, gamepad_descriptor(), &err);
    CHECK_EQ(a.size(), sizeof(wsmbus_hid_desc) + gamepad_descriptor().size());
    wsmbus_hid_desc h;
    std::memcpy(&h, a.data(), sizeof(h));
    // What the kext checks before it publishes an IOHIDDevice (WsmBusPCI::hidAnnounce).
    CHECK(h.version >= 1 && h.report_desc_len == gamepad_descriptor().size() && h.max_input_report <= WSMBUS_HID_REPORT_MAX);
    CHECK(h.vendor_id == 0x045E && h.product_id == 0x028E && h.primary_usage_page == 1 && h.primary_usage == 5);
    CHECK(std::memcmp(a.data() + sizeof(h), gamepad_descriptor().data(), gamepad_descriptor().size()) == 0);
    std::vector<uint8_t> broken = {0xC0};
    CHECK(make_hid_announce(WSMBUS_HID_KIND_OTHER, 1, 2, broken, &err).empty());
    CHECK(!err.empty());
}

using KReport = std::array<uint8_t, kKeyboardReport>;
static KReport press(KeyboardTranslator& k, uint16_t code, uint16_t flags = 0) {
    auto r = k.key({code, flags});
    return r ? *r : KReport{0xEE};
}

static void test_keyboard() {
    KeyboardTranslator k;
    // Shift + A
    KReport r = press(k, 0x2A);
    CHECK(r[0] == 0x02 && r[2] == 0);
    r = press(k, 0x1E);
    CHECK(r[0] == 0x02 && r[2] == 0x04);
    CHECK(!k.key({0x1E, 0}));                          // auto-repeat: no new report
    r = press(k, 0x1E, kRiKeyBreak);
    CHECK(r[0] == 0x02 && r[2] == 0);
    r = press(k, 0x2A, kRiKeyBreak);
    CHECK(r == KReport{});
    // E0 keys: right Ctrl, arrows, Windows key -> GUI (Command), keypad Enter vs Enter.
    CHECK(press(k, 0x1D, kRiKeyE0)[0] == 0x10);
    CHECK(press(k, 0x1D, kRiKeyE0 | kRiKeyBreak)[0] == 0);
    CHECK(press(k, 0x48, kRiKeyE0)[2] == 0x52);
    k.key({0x48, kRiKeyE0 | kRiKeyBreak});
    CHECK(press(k, 0x5B, kRiKeyE0)[0] == 0x08);
    k.key({0x5B, kRiKeyE0 | kRiKeyBreak});
    CHECK(usage_for_scancode(0x1C, false) == 0x28 && usage_for_scancode(0x1C, true) == 0x58);
    CHECK(!k.key({0x2A, kRiKeyE0}));                   // fake shift around Print Screen: ignored
    // Pause = E1 1D + 45; must not also press Num Lock.
    CHECK(press(k, 0x1D, kRiKeyE1)[2] == 0x48);
    CHECK(!k.key({0x45, 0}));
    CHECK(press(k, 0x1D, kRiKeyE1 | kRiKeyBreak)[2] == 0);
    CHECK(!k.key({0x45, kRiKeyBreak}));
    CHECK(press(k, 0x45)[2] == 0x53);                  // Num Lock itself still works
    k.key({0x45, kRiKeyBreak});
    // Function keys, ISO key, F13+.
    CHECK(usage_for_scancode(0x3B, false) == 0x3A && usage_for_scancode(0x58, false) == 0x45);
    CHECK(usage_for_scancode(0x56, false) == 0x64 && usage_for_scancode(0x64, false) == 0x68 && usage_for_scancode(0x76, false) == 0x73);
    CHECK(usage_for_scancode(0x200, false) == 0);
    // 7 keys: rollover error, then back to normal when one is released.
    const uint16_t seven[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16};
    for (auto c : seven) r = press(k, c);
    CHECK(r[2] == 0x01 && r[7] == 0x01);
    r = press(k, 0x16, kRiKeyBreak);
    CHECK(r[2] == 0x14 && r[3] == 0x1A && r[7] == 0x1C);               // Q W E R T Y in press order
    // Focus lost with keys held: everything up.
    CHECK(k.release_all() == KReport{});
    CHECK(k.report() == KReport{});
}

static int16_t s16(uint8_t lo, uint8_t hi) { return static_cast<int16_t>(uint16_t(lo | hi << 8)); }

static void test_mouse() {
    MouseTranslator m;
    auto r = m.event({0, 0x0001, 0, 5, -3});           // left down, move
    CHECK_EQ(r.size(), size_t{1});
    CHECK(r[0][0] == 1 && s16(r[0][1], r[0][2]) == 5 && s16(r[0][3], r[0][4]) == -3);
    r = m.event({0, 0x0004 | 0x0040, 0, 0, 0});        // right + button 4 down
    CHECK(r[0][0] == (1 | 2 | 8));
    r = m.event({0, 0x0002 | 0x0008 | 0x0080, 0, 0, 0});
    CHECK(r[0][0] == 0);
    r = m.event({0, 0x0100, 0, 0, 0});                 // button 5
    CHECK(r[0][0] == 16);
    m.event({0, 0x0200, 0, 0, 0});
    // Wheel: one notch up, then a high-resolution wheel in quarter notches.
    r = m.event({0, kRiMouseWheel, 120, 0, 0});
    CHECK(int8_t(r[0][5]) == 1);
    int notches = 0;
    for (int i = 0; i < 8; i++) notches += int8_t(m.event({0, kRiMouseWheel, -30, 0, 0})[0][5]);
    CHECK_EQ(notches, -2);
    r = m.event({0, kRiMouseHWheel, 240, 0, 0});
    CHECK(int8_t(r[0][6]) == 2);
    // Huge motion is split, nothing lost.
    r = m.event({0, 0, 0, 70000, -40000});
    CHECK_EQ(r.size(), size_t{3});
    int32_t sx = 0, sy = 0;
    for (auto& x : r) sx += s16(x[1], x[2]), sy += s16(x[3], x[4]);
    CHECK(sx == 70000 && sy == -40000);
    // Absolute pointers (remote desktop, tablets): buttons only.
    r = m.event({kMouseMoveAbsolute, 0x0001, 0, 30000, 30000});
    CHECK(r.size() == 1 && r[0][0] == 1 && s16(r[0][1], r[0][2]) == 0);
    CHECK(m.release_all() == (std::array<uint8_t, kMouseReport>{}));
    CHECK_EQ(m.buttons(), uint8_t{0});
}

static void test_gamepad() {
    XPad p;
    auto r = gamepad_report(p);
    CHECK(r[0] == 0 && r[1] == 0 && r[2] == 8);        // nothing pressed, hat centred
    p.buttons = xbtn::A | xbtn::Start | xbtn::Guide | xbtn::Up | xbtn::Right;
    r = gamepad_report(p);
    CHECK(r[0] == (1 | 0x80) && r[1] == 0x04);         // A = 1, Start = 8, Guide = 11
    CHECK(r[2] == 1);                                  // up-right
    p.buttons = xbtn::Up | xbtn::Down | xbtn::Left;    // opposite directions cancel
    CHECK(gamepad_report(p)[2] == 6);
    p.buttons = xbtn::Down;
    CHECK(gamepad_report(p)[2] == 4);
    p = XPad{};
    p.lx = -32768;
    p.ly = 32767;                                      // full up on XInput = full up (negative) on HID
    p.ry = -32768;
    p.left_trigger = 255;
    r = gamepad_report(p);
    CHECK(s16(r[3], r[4]) == -32767);
    CHECK(s16(r[5], r[6]) == -32767);
    CHECK(s16(r[9], r[10]) == 32767);
    CHECK(r[11] == 255 && r[12] == 0);
    auto rb = rumble_from_output(std::vector<uint8_t>{255, 128});
    CHECK(rb && rb->left == 65535 && rb->right == 128 * 257);
    CHECK(!rumble_from_output(std::vector<uint8_t>{1}));
}

static void test_ids_and_policy() {
    uint16_t v = 0, p = 0;
    CHECK(parse_vid_pid(R"(\\?\HID#VID_046D&PID_C52B&MI_00#7&2a3b&0&0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd})", v, p));
    CHECK(v == 0x046D && p == 0xC52B);
    CHECK(parse_vid_pid(R"(\\?\hid#vid_045e&pid_0b12&ig_00#8&1&0#{...})", v, p) && v == 0x045E && p == 0x0B12);
    CHECK(!parse_vid_pid(R"(\\?\ACPI#PNP0303#4&1d401fb5&0#{884b96c3-56ef-11d1-bc8c-00a0c91405dd})", v, p));
    CHECK(!parse_vid_pid("VID_12G4&PID_0001", v, p));
    CHECK(!parse_vid_pid("VID_12", v, p));

    InputDevice kb{Kind::Keyboard, 0x046D, 0xC31C, -1, R"(\\?\HID#VID_046D&PID_C31C#1)", "Logitech K120"};
    InputDevice pad{Kind::Gamepad, 0x045E, 0x0B12, 1, "", "Xbox Controller"};
    InputDevice ps2{Kind::Keyboard, 0, 0, -1, R"(\\?\ACPI#PNP0303#4&1d401fb5&0)", "PS/2"};
    // Defaults: pads while focused, keyboards/mice off (the VM window already types into the Mac).
    CHECK(decide(kb, {}) == Forward::Never);
    CHECK(decide(pad, {}) == Forward::Focused);
    std::vector<InputRule> rules = {{"046d:c31c", Forward::Always}, {"xinput:1", Forward::Never}, {"gamepad", Forward::Always},
                                    {"path:pnp0303", Forward::Focused}};
    CHECK(decide(kb, rules) == Forward::Always);
    CHECK(decide(pad, rules) == Forward::Never);       // first match wins
    pad.xinput_slot = 2;
    CHECK(decide(pad, rules) == Forward::Always);
    CHECK(decide(ps2, rules) == Forward::Focused);
    CHECK(forward_now(Forward::Focused, true) && !forward_now(Forward::Focused, false));
    CHECK(forward_now(Forward::Always, false) && !forward_now(Forward::Never, true));
    CHECK(valid_match("Keyboard") && valid_match("045E:0B12") && valid_match("xinput:3") && valid_match("*"));
    CHECK(!valid_match("xinput:4") && !valid_match("045e:0b1") && !valid_match("045e-0b12") && !valid_match("path:") && !valid_match("joystick"));
    Forward f;
    CHECK(parse_forward("always", f) && f == Forward::Always && !parse_forward("on", f));
    CHECK(device_key(kb) == "046d:c31c" && device_key(pad) == "xinput:2");
    CHECK(device_key(ps2).rfind("path:", 0) == 0);
    CHECK(hid_kind(Kind::Mouse) == WSMBUS_HID_KIND_MOUSE);
}

int main() {
    test_synthesized_descriptors();
    test_descriptor_errors();
    test_announce();
    test_keyboard();
    test_mouse();
    test_gamepad();
    test_ids_and_policy();
    return finish("wsm_input_tests");
}
