// raw_input.cpp - Raw Input keyboards/mice and XInput pads for WSM's virtual HID devices (include/wsm/devices/input/raw_input.hpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <xinput.h>

#include <array>
#include <atomic>
#include <future>
#include <map>
#include <mutex>
#include <thread>

#include "wsm/devices/input/raw_input.hpp"

namespace wsm::devices::input {
namespace {

constexpr uint16_t kWsmVendor = 0x1234;   // QEMU's test vendor id, as the wsm-uvc camera; products 'W'1..3
uint16_t wsm_product(Kind k) { return k == Kind::Keyboard ? 0x5701 : k == Kind::Mouse ? 0x5702 : 0x5703; }

const std::vector<uint8_t>& descriptor_for(Kind k) {
    return k == Kind::Keyboard ? keyboard_descriptor() : k == Kind::Mouse ? mouse_descriptor() : gamepad_descriptor();
}

uint64_t now_ns() {
    static const LONGLONG freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart / freq) * 1000000000ull + static_cast<uint64_t>(c.QuadPart % freq) * 1000000000ull / static_cast<uint64_t>(freq);
}

std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// XInputGetStateEx writes a slightly larger structure than XINPUT_STATE on some versions: give it room.
struct PadState {
    XINPUT_STATE s;
    DWORD reserved[4];
};
using GetStateFn = DWORD(WINAPI*)(DWORD, PadState*);
using SetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);

} // namespace

struct InputHost::Impl {
    HidSink& sink;
    std::vector<InputRule> rules;
    mutable std::mutex mu;   // devices, rules, and every sink call
    std::atomic<bool> focused{false};
    std::atomic<bool> quit{false};
    std::thread win_th, pad_th;
    HWND hwnd = nullptr;
    std::atomic<DWORD> win_tid{0};

    struct Dev {
        InputDevice info;
        Forward fwd = Forward::Never;
        int handle = -1;
        KeyboardTranslator kb;
        MouseTranslator ms;
        DWORD packet = 0;
    };
    std::map<HANDLE, Dev> raw;           // Raw Input keyboards and mice
    std::array<Dev, 4> pads;             // XInput slots
    std::array<bool, 4> pad_present{};
    HMODULE xinput = nullptr;
    GetStateFn get_state = nullptr;
    SetStateFn set_state = nullptr;

    Impl(HidSink& s, std::vector<InputRule> r) : sink(s), rules(std::move(r)) {}

    // ---- policy (mu held) ----
    void apply(Dev& d) {
        d.fwd = decide(d.info, rules);
        if (d.fwd == Forward::Never && d.handle >= 0) {
            neutral(d);
            sink.remove(d.handle);
            d.handle = -1;
        } else if (d.fwd != Forward::Never && d.handle < 0) {
            uint16_t vid = d.info.vid, pid = d.info.pid;
            if (!vid && !pid) vid = kWsmVendor, pid = wsm_product(d.info.kind);
            auto ann = make_hid_announce(hid_kind(d.info.kind), vid, pid, descriptor_for(d.info.kind));
            d.handle = ann.empty() ? -1 : sink.add(d.info, ann);
        }
    }
    void send(Dev& d, std::span<const uint8_t> r) {
        if (d.handle >= 0 && forward_now(d.fwd, focused)) sink.report(d.handle, r, now_ns());
    }
    // Everything up on the Mac side, whatever the policy says right now.
    void neutral(Dev& d) {
        if (d.handle < 0) return;
        if (d.info.kind == Kind::Keyboard) {
            auto r = d.kb.release_all();
            sink.report(d.handle, r, now_ns());
        } else if (d.info.kind == Kind::Mouse) {
            auto r = d.ms.release_all();
            sink.report(d.handle, r, now_ns());
        } else {
            auto r = gamepad_report(XPad{});
            sink.report(d.handle, r, now_ns());
            if (set_state && d.info.xinput_slot >= 0) {
                XINPUT_VIBRATION v{};
                set_state(static_cast<DWORD>(d.info.xinput_slot), &v);
            }
        }
    }
    void drop(Dev& d) {
        if (d.handle >= 0) {
            neutral(d);
            sink.remove(d.handle);
            d.handle = -1;
        }
    }

    // ---- Raw Input ----
    void arrive(HANDLE h) {
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT sz = sizeof(info);
        if (GetRawInputDeviceInfoW(h, RIDI_DEVICEINFO, &info, &sz) == static_cast<UINT>(-1)) return;
        if (info.dwType != RIM_TYPEKEYBOARD && info.dwType != RIM_TYPEMOUSE) return;
        wchar_t name[512] = {};
        UINT n = 512;
        if (GetRawInputDeviceInfoW(h, RIDI_DEVICENAME, name, &n) == static_cast<UINT>(-1)) name[0] = 0;
        std::lock_guard<std::mutex> lk(mu);
        if (raw.count(h)) return;
        Dev d;
        d.info.kind = info.dwType == RIM_TYPEKEYBOARD ? Kind::Keyboard : Kind::Mouse;
        d.info.path = narrow(name);
        parse_vid_pid(d.info.path, d.info.vid, d.info.pid);
        d.info.name = std::string(kind_name(d.info.kind)) + " " + device_key(d.info);
        auto& slot = raw[h] = std::move(d);
        apply(slot);
    }
    void leave(HANDLE h) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = raw.find(h);
        if (it == raw.end()) return;
        drop(it->second);
        raw.erase(it);
    }
    void input(HRAWINPUT hri) {
        alignas(8) uint8_t buf[sizeof(RAWINPUT) + 64];
        UINT sz = sizeof(buf);
        if (GetRawInputData(hri, RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) return;
        const auto* ri = reinterpret_cast<const RAWINPUT*>(buf);
        if (!ri->header.hDevice) return;   // injected (SendInput): not a device, never forwarded
        std::lock_guard<std::mutex> lk(mu);
        auto it = raw.find(ri->header.hDevice);
        if (it == raw.end() || it->second.handle < 0) return;
        Dev& d = it->second;
        if (ri->header.dwType == RIM_TYPEKEYBOARD) {
            const RAWKEYBOARD& k = ri->data.keyboard;
            if (k.MakeCode == 0 || k.MakeCode == KEYBOARD_OVERRUN_MAKE_CODE) return;
            if (!forward_now(d.fwd, focused)) return;   // not even state: keys pressed while unfocused stay on Windows
            if (auto r = d.kb.key({k.MakeCode, k.Flags})) send(d, *r);
        } else if (ri->header.dwType == RIM_TYPEMOUSE) {
            const RAWMOUSE& m = ri->data.mouse;
            if (!forward_now(d.fwd, focused)) return;
            RawMouse rm{m.usFlags, m.usButtonFlags, static_cast<int16_t>(m.usButtonData), m.lLastX, m.lLastY};
            for (const auto& r : d.ms.event(rm)) send(d, r);
        }
    }

    static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_INPUT:
            if (self) self->input(reinterpret_cast<HRAWINPUT>(lp));
            break;   // DefWindowProc frees the input
        case WM_INPUT_DEVICE_CHANGE:
            if (self) {
                if (wp == GIDC_ARRIVAL) self->arrive(reinterpret_cast<HANDLE>(lp));
                else if (wp == GIDC_REMOVAL) self->leave(reinterpret_cast<HANDLE>(lp));
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void window_thread(std::promise<bool>* ready) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmInputHost";
        RegisterClassExW(&wc);   // fails harmlessly if already registered by an earlier start()
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        bool ok = hwnd != nullptr;
        if (ok) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            RAWINPUTDEVICE rid[2] = {{0x01, 0x06, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd},
                                     {0x01, 0x02, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd}};
            ok = RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE)) != FALSE;
        }
        if (ok) {   // devices present before registration (DEVNOTIFY may also report them: arrive() ignores repeats)
            UINT n = 0;
            GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
            std::vector<RAWINPUTDEVICELIST> list(n);
            if (n && GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST)) != static_cast<UINT>(-1))
                for (UINT i = 0; i < n; i++) arrive(list[i].hDevice);
        }
        win_tid = GetCurrentThreadId();
        ready->set_value(ok);
        if (!ok) {
            if (hwnd) DestroyWindow(hwnd);
            return;
        }
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
        RAWINPUTDEVICE off[2] = {{0x01, 0x06, RIDEV_REMOVE, nullptr}, {0x01, 0x02, RIDEV_REMOVE, nullptr}};
        RegisterRawInputDevices(off, 2, sizeof(RAWINPUTDEVICE));
    }

    // ---- XInput ----
    void pad_thread() {
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);   // before Windows 10 1803: ~1-15 ms
        for (uint64_t tick = 0; !quit; tick++) {
            for (DWORD s = 0; s < 4; s++) {
                if (!pad_present[s] && tick % 250 != 0) continue;   // empty slots: once a second
                PadState ps{};
                DWORD rc = get_state(s, &ps);
                const XINPUT_STATE& st = ps.s;
                std::lock_guard<std::mutex> lk(mu);
                Dev& d = pads[s];
                if (rc == ERROR_SUCCESS && !pad_present[s]) {
                    pad_present[s] = true;
                    d = Dev{};
                    d.info.kind = Kind::Gamepad;
                    d.info.xinput_slot = static_cast<int>(s);
                    d.info.name = "Xbox controller " + std::to_string(s + 1);
                    apply(d);
                } else if (rc != ERROR_SUCCESS && pad_present[s]) {
                    pad_present[s] = false;
                    drop(d);
                    continue;
                }
                if (rc == ERROR_SUCCESS && st.dwPacketNumber != d.packet) {
                    d.packet = st.dwPacketNumber;
                    const XINPUT_GAMEPAD& g = st.Gamepad;
                    auto r = gamepad_report({g.wButtons, g.bLeftTrigger, g.bRightTrigger, g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY});
                    send(d, r);
                }
            }
            if (timer) {
                LARGE_INTEGER due;
                due.QuadPart = -40000;   // 4 ms (250 Hz)
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 100);
            } else {
                Sleep(4);
            }
        }
        if (timer) CloseHandle(timer);
    }
};

InputHost::InputHost(HidSink& sink, std::vector<InputRule> rules) : impl_(std::make_unique<Impl>(sink, std::move(rules))) {}

InputHost::~InputHost() {
    stop();
    if (impl_->xinput) FreeLibrary(impl_->xinput);
}

int32_t InputHost::start() {
    Impl& m = *impl_;
    if (m.win_th.joinable()) return 0;
    m.quit = false;
    std::promise<bool> ready;
    auto fut = ready.get_future();
    m.win_th = std::thread([&m, &ready] { m.window_thread(&ready); });
    if (!fut.get()) {
        m.win_th.join();
        return WSMBUS_E_IO;
    }
    if (!m.xinput) {
        m.xinput = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m.xinput) {
            // Ordinal 100 is XInputGetStateEx (same signature, also reports the Guide button); fall back to the public one.
            m.get_state = reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(GetProcAddress(m.xinput, MAKEINTRESOURCEA(100))));
            if (!m.get_state) m.get_state = reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(GetProcAddress(m.xinput, "XInputGetState")));
            m.set_state = reinterpret_cast<SetStateFn>(reinterpret_cast<void*>(GetProcAddress(m.xinput, "XInputSetState")));
        }
    }
    if (m.get_state) m.pad_th = std::thread([&m] { m.pad_thread(); });   // no XInput: keyboards and mice only
    return 0;
}

void InputHost::stop() {
    Impl& m = *impl_;
    m.quit = true;
    if (m.pad_th.joinable()) m.pad_th.join();
    if (m.win_th.joinable()) {
        if (m.hwnd) PostMessageW(m.hwnd, WM_CLOSE, 0, 0);
        m.win_th.join();
        m.hwnd = nullptr;
    }
    std::lock_guard<std::mutex> lk(m.mu);
    for (auto& [h, d] : m.raw) m.drop(d);
    m.raw.clear();
    for (size_t s = 0; s < 4; s++) {
        m.drop(m.pads[s]);
        m.pad_present[s] = false;
    }
}

void InputHost::set_vm_focused(bool f) {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    if (m.focused.exchange(f) == f || f) return;
    // Focus left: what the Mac sees as held is released (devices shared "always" keep their state).
    for (auto& [h, d] : m.raw)
        if (d.fwd == Forward::Focused) m.neutral(d);
    for (auto& d : m.pads)
        if (d.fwd == Forward::Focused) m.neutral(d);
}

void InputHost::set_rules(std::vector<InputRule> rules) {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    m.rules = std::move(rules);
    for (auto& [h, d] : m.raw) m.apply(d);
    for (size_t s = 0; s < 4; s++)
        if (m.pad_present[s]) m.apply(m.pads[s]);
}

void InputHost::output(int handle, std::span<const uint8_t> report) {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    if (!m.set_state || handle < 0) return;
    for (size_t s = 0; s < 4; s++) {
        if (!m.pad_present[s] || m.pads[s].handle != handle) continue;
        if (auto r = rumble_from_output(report)) {
            XINPUT_VIBRATION v{r->left, r->right};
            m.set_state(static_cast<DWORD>(s), &v);
        }
    }
}

std::vector<InputHost::Listed> InputHost::devices() const {
    const Impl& m = *impl_;
    std::lock_guard<std::mutex> lk(m.mu);
    std::vector<Listed> out;
    for (const auto& [h, d] : m.raw) out.push_back({d.info, d.fwd, d.handle});
    for (size_t s = 0; s < 4; s++)
        if (m.pad_present[s]) out.push_back({m.pads[s].info, m.pads[s].fwd, m.pads[s].handle});
    return out;
}

} // namespace wsm::devices::input
