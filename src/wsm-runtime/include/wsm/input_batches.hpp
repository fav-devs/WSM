#pragma once
#include <deque>
#include <string>
#include <vector>
#include <utility>
#include <set>
#include <cstdint>

namespace wsm::runtime {
inline std::string input_key_code(const std::string& events) {
    auto type = events.find("\"qcode\"");
    if (type == std::string::npos) return {};
    auto data = events.find("\"data\":\"", type);
    if (data == std::string::npos) return {};
    data += 8;
    const auto end = events.find('"', data);
    return end == std::string::npos ? std::string{} : events.substr(data, end - data);
}
inline std::string released_input_events(const std::set<std::string>& held_keys) {
    std::string out;
    for (auto button : {"left","right","middle"}) {
        if (!out.empty()) out += ',';
        out += "{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + std::string(button) + "\"}}";
    }
    std::set<std::string> keys = held_keys;
    for (auto key : {"shift","shift_r","ctrl","ctrl_r","meta_l","meta_r","alt","alt_r"}) keys.insert(key);
    for (const auto& key : keys) out += ",{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + key + "\"}}}";
    return out;
}
// Pace only a burst which can overrun USB HID's 10 ms polling queue. Human
// input already spaced in time must not pay a sleep after every transition.
struct InputCadence {
    int64_t keyboard_due = 0, pointer_due = 0;
    static int interval(const std::string& events) {
        const auto key = input_key_code(events);
        if (!key.empty()) {
            // Extended PC scancodes occupy two entries in QEMU's HID queue.
            static const std::set<std::string> extended = {"ctrl_r", "alt_r", "meta_l", "meta_r",
                "insert", "delete", "home", "end", "pgup", "pgdn", "left", "right", "up", "down", "kp_divide"};
            // The keyboard is polled every 1 ms (WSM's QEMU, usb-kbd bInterval 4) and QEMU passes
            // one key change per poll: 2 ms keeps each change in a poll of its own.
            return extended.count(key) ? 3 : 2;
        }
        // Wheel notches are merged into one HID report per batch (see synchronized_input_batches):
        // a short gap keeps QEMU's report queue from overflowing during a fast scroll.
        if (events.find("\"wheel-") != std::string::npos && events.find("\"left\"") == std::string::npos &&
            events.find("\"right\"") == std::string::npos && events.find("\"middle\"") == std::string::npos) return 4;
        // Buttons go through the USB tablet, which macOS polls every 1 ms (high-speed endpoint,
        // bInterval 4): 3 ms keeps a press and its release in separate reports. (The keyboard
        // is polled every 1 ms too, hence 2 ms above.)
        return events.find("\"down\"") != std::string::npos ? 3 : 0;
    }
    int64_t wheel_due = 0;
    static bool wheel(const std::string& events) {
        return events.find("\"wheel-") != std::string::npos && input_key_code(events).empty();
    }
    int64_t wait_ms(const std::string& events, int64_t now) const {
        if (!interval(events)) return 0;
        auto due = input_key_code(events).empty() ? pointer_due : keyboard_due;
        // Sideways scrolling is Shift + wheel on two USB devices: the wheel's report waits for
        // the keyboard's (Shift down), and the next key for the wheel's (Shift up after it).
        if (wheel(events) && keyboard_due > due) due = keyboard_due;
        if (!input_key_code(events).empty() && wheel_due > due) due = wheel_due;
        return due > now ? due - now : 0;
    }
    void delivered(const std::string& events, int64_t now) {
        const auto gap = interval(events);
        if (!gap) return;
        (input_key_code(events).empty() ? pointer_due : keyboard_due) = now + gap;
        if (wheel(events)) wheel_due = now + gap;
    }
};
// A warp item: "P<gx> <gy> <nudge_x> <ay>" (see WindowStreamer::queue_abs). False if `batch` is not one.
inline bool parse_warp_item(const std::string& batch, int& gx, int& gy, int& nudge_x, int& ay) {
    if (batch.empty() || batch[0] != 'P') return false;
    long v[4] = {};
    size_t i = 1;
    for (int k = 0; k < 4; ++k) {
        if (k && (i >= batch.size() || batch[i++] != ' ')) return false;
        const bool neg = i < batch.size() && batch[i] == '-';
        if (neg) ++i;
        const size_t start = i;
        long x = 0;
        while (i < batch.size() && batch[i] >= '0' && batch[i] <= '9' && i - start < 6) x = x * 10 + (batch[i++] - '0');
        if (i == start) return false;
        v[k] = neg ? -x : x;
    }
    if (i != batch.size()) return false;
    gx = static_cast<int>(v[0]); gy = static_cast<int>(v[1]); nudge_x = static_cast<int>(v[2]); ay = static_cast<int>(v[3]);
    return true;
}
// QEMU synchronizes HID state once per input-send-event command. A press and
// release in one command can collapse to no click. Coalesce pointer moves; wheel notches ('W'
// events) each get a report of their own (see kMaxNotchesPerReport), 4 ms apart.
inline std::vector<std::string> synchronized_input_batches(const std::deque<std::string>& events) {
    std::vector<std::string> batches;
    std::string movement;
    int wheel_batch = -1, wheel_notches = 0;
    bool wheel_up = false;
    // One notch per report: macOS scrolls a report carrying several notches as if it were about
    // one pixel (measured in Finder on macOS 27: 3 notches in one report 1 px, in three reports
    // 41 px). The 4 ms cadence between reports keeps a fast scroll quick.
    constexpr int kMaxNotchesPerReport = 1;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto& event = events[i];
        if (event.empty()) continue;
        if (event[0] == 'M') { movement = event.substr(1); continue; }
        // 'P': the guest cursor has to change displays first (canvas display, docs/canvas-display.md). It is a batch of
        // its own, kept with its 'P' (the input thread runs the warp instead of sending it to QEMU), after the movement
        // queued before it (that belongs to the display the cursor is on now).
        if (event[0] == 'P') {
            if (!movement.empty()) { batches.push_back(std::move(movement)); movement.clear(); }
            wheel_batch = -1;
            batches.push_back(event);
            continue;
        }
        // Shift released and pressed again between two sideways notches (see on_scroll): keep it
        // held, so the notches merge into one report.
        static const std::string shift_up = "E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}";
        static const std::string shift_down = "E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}";
        if (event == shift_up && i + 1 < events.size() && events[i + 1] == shift_down) { ++i; continue; }
        if (event[0] == 'W') {
            const bool up = event.find("wheel-up") != std::string::npos;
            int notches = 0;
            for (size_t at = event.find("\"down\":true"); at != std::string::npos; at = event.find("\"down\":true", at + 1)) ++notches;
            if (wheel_batch >= 0 && wheel_batch + 1 == static_cast<int>(batches.size()) && up == wheel_up &&
                wheel_notches + notches <= kMaxNotchesPerReport) {
                std::string& merged = batches[static_cast<size_t>(wheel_batch)];
                if (!movement.empty()) { merged += ','; merged += movement; movement.clear(); }
                merged += ',';
                merged += event.substr(1);
                wheel_notches += notches;
                continue;
            }
            std::string batch = std::move(movement); movement.clear();
            if (!batch.empty()) batch += ',';
            batch += event.substr(1);
            batches.push_back(std::move(batch));
            wheel_batch = static_cast<int>(batches.size()) - 1;
            wheel_notches = notches;
            wheel_up = up;
            continue;
        }
        wheel_batch = -1;
        std::string batch = std::move(movement); movement.clear();
        if (!batch.empty()) batch += ',';
        batch += event[0] == 'E' ? event.substr(1) : event;
        batches.push_back(std::move(batch));
    }
    if (!movement.empty()) batches.push_back(std::move(movement));
    return batches;
}
}
