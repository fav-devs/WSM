#include "wsm/runtime_host.hpp"
#include "wsm/macos27.hpp"
#include "wsm/opencore_switch.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/guest_drop.hpp"
#include "wsm/event_log.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/winshot_client.hpp"
#include "wsm/canvas_display.hpp"
#include "wsm/multi_display.hpp"
#include "wsm/guest_display_api.hpp"
#include "wsm/window_owner.hpp"
#include "wsm/text_input.hpp"
#include "wsm/desktop_input.hpp"
#include "wsm/desktop_window.hpp"
#include "wsm/setup_assistant.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/window_sync.hpp"
#include "wsm/runtime_desktop.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/window_pixels.hpp"
#include "wsm/input_batches.hpp"
#include "wsm/window_focus.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/host_timezone.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <shlobj.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <algorithm>
#include <climits>
#include <tuple>
#include <cstdlib>
#include <cctype>
#include <set>
#include <optional>
#include <iterator>

namespace wsm::runtime {

namespace {

std::string b64_decode(const std::string& in) {
    static int T[256]; static bool init = false;
    if (!init) {
        for (int& v : T) v = -1;
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(a[i])] = i;
        init = true;
    }
    std::string out; int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (T[c] < 0) continue;
        val = (val << 6) + T[c]; bits += 6;
        if (bits >= 0) { out.push_back(static_cast<char>((val >> bits) & 0xFF)); bits -= 8; }
    }
    return out;
}

std::string b64_encode(const std::string& in) {
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c; bits += 8;
        while (bits >= 0) { out.push_back(a[(val >> bits) & 0x3F]); bits -= 6; }
    }
    if (bits > -6) out.push_back(a[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

const char* const kDisconnected = "\x01";  // apply_window_list: watcher lost the runtime
constexpr int64_t kLostGraceMs = 30000;   // how long Mac windows stay up while the reporter reconnects

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Runtime-side window reporter. Prints "S <w> <h>" once, then "W <list>" whenever the set of
// windows or their geometry changes ("K" as a keepalive otherwise). Entries are
// wid|pid|layer|x|y|w|h|owner|bundle, separated by ';'. Runs until the SSH session closes.
const char* kWindowScript = R"JXA(
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
// Declared as returning an object, so the list can be released below: JXA never does, and the
// reporter grew by ~200 MB an hour (#219).
ObjC.bindFunction('CGWindowListCopyWindowInfo', ['id', ['unsigned int', 'unsigned int']]);
var so = $.NSFileHandle.fileHandleWithStandardOutput;
function out(s) { so.writeData($(s + "\n").dataUsingEncoding($.NSUTF8StringEncoding)); }
// The runtime's desktop is one flat colour. Nothing else is ever shown, and the host turns
// that colour transparent where it shows through a window's rounded corners.
try {
  var dir = "/Users/wsm/Library/Application Support/WSM", png = dir + "/backdrop.png";
  var fm = $.NSFileManager.defaultManager;
  fm.createDirectoryAtPathWithIntermediateDirectoriesAttributesError(dir, true, $(), null);
  if (!fm.fileExistsAtPath(png)) {
    var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
      null, 8, 8, 8, 3, false, false, "NSDeviceRGBColorSpace", 0, 0);
    var c = $.NSColor.colorWithDeviceRedGreenBlueAlpha(18/255, 20/255, 22/255, 1);
    for (var y = 0; y < 8; y++) for (var x = 0; x < 8; x++) rep.setColorAtXY(c, x, y);
    rep.representationUsingTypeProperties(4 /* PNG */, $()).writeToFileAtomically(png, true);
  }
  var u = $.NSURL.fileURLWithPath(png), ws = $.NSWorkspace.sharedWorkspace, sc = $.NSScreen.mainScreen;
  var cur = ws.desktopImageURLForScreen(sc);
  if (!cur || cur.isNil() || ObjC.unwrap(cur.path) != png) ws.setDesktopImageURLForScreenOptionsError(u, sc, $(), null);
} catch (e) {}
var f = $.NSScreen.mainScreen.frame;
var scrW = Math.round(f.size.width), scrH = Math.round(f.size.height), scrTick = 0;
// The menu bar's height in points (27's is taller than 26's), for the hover bar's strip; "" when it can't be told.
function menuBar() {
  try {
    var s = $.NSScreen.mainScreen, sf = s.frame, vf = s.visibleFrame;
    var mh = Math.round(sf.size.height - (vf.origin.y + vf.size.height));
    return mh >= 18 && mh <= 44 ? " " + mh : "";
  } catch (e) { return ""; }
}
out("S " + scrW + " " + scrH + menuBar());
// The host may change the resolution (DISPLAY): the size is read again about once a second, from the
// window server (NSScreen caches it in a process without a run loop).
function screenSize() {
  try {                                         // the mode's size in points: plain integers, safe to bridge
    var m = $.CGDisplayCopyDisplayMode($.CGMainDisplayID());
    if (m) {
      var mw = Number($.CGDisplayModeGetWidth(m)), mh = Number($.CGDisplayModeGetHeight(m));
      $.CGDisplayModeRelease(m);
      if (mw > 0 && mh > 0) return [Math.round(mw), Math.round(mh)];
    }
  } catch (e) {}
  try { var b = $.CGDisplayBounds($.CGMainDisplayID()); if (b && b.size && b.size.width > 0) return [Math.round(b.size.width), Math.round(b.size.height)]; } catch (e) {}
  return null;
}
var skip = {"Window Server":1,"Dock":1,"SystemUIServer":1,"Control Center":1,"Spotlight":1,
  "Notification Center":1,"NotificationCenter":1,"WindowManager":1,"Wallpaper":1,"loginwindow":1,
  "TextInputMenuAgent":1,"TextInputSwitcher":1,"universalAccessAuthWarn":1,"CursorUIViewService":1,
  "KeyboardSetupAssistant":1,"Installer Progress":1};
var bundles = {};
function bid(pid) {
  if (bundles[pid] !== undefined) return bundles[pid];
  var a = $.NSRunningApplication.runningApplicationWithProcessIdentifier(pid);
  var b = (a && a.bundleIdentifier && !a.bundleIdentifier.isNil()) ? ObjC.unwrap(a.bundleIdentifier) : "";
  if (a && a.executableURL && !a.executableURL.isNil() && ObjC.unwrap(a.executableURL.lastPathComponent) === "talagentd") b = "__WSM_RESTORE_PLACEHOLDER__";
  if (b) bundles[pid] = b; return b;
}
var last = "", n = 0, lastSetup = null, iter = 0;
// The pasteboard's changeCount never changes in this process (no run loop takes its
// notifications: issue #163, Mac copies never reached Windows), so the text itself is compared,
// by its length and hash, a few times a second.
var pb = $.NSPasteboard.generalPasteboard, pbKey = null, pbTick = 0;
function pbText() { var t = pb.stringForType("public.utf8-plain-text"); return (t && !t.isNil()) ? t : null; }
(function () { var t = pbText(); pbKey = t ? t.length + ":" + t.hash : ""; })();
// Guest events (docs/guest-host-protocol.md): `wsm-guest-agent pump` runs the host's commands from
// ~/Library/Caches/WSM/host-commands (send_guest_command) and prints queued "N "/"U " lines, which
// are passed on here. It runs about once a second while something is waiting, else every 10 s
// (that also tells the guest a host is listening). Without the agent installed nothing changes.
var gfm = $.NSFileManager.defaultManager, gHome = "/Users/wsm";
var gAgents = [gHome + "/bin/wsm-guest-agent", "/usr/local/bin/wsm-guest-agent"];
var gOutbox = gHome + "/Library/Application Support/WSM/outbox", gCmds = gHome + "/Library/Caches/WSM/host-commands";
var gTick = 0, gLast = 0, gCmdSize = -1;
function guestPumpDue() {
  var a = gfm.attributesOfItemAtPathError(gCmds, null), size = 0;
  if (a && !a.isNil()) size = ObjC.unwrap(a.objectForKey("NSFileSize")) || 0;
  if (size != gCmdSize) { gCmdSize = size; return true; }
  var l = ObjC.deepUnwrap(gfm.contentsOfDirectoryAtPathError(gOutbox, null)) || [];
  for (var i = 0; i < l.length; i++) if (/\.line$/.test(l[i])) return true;
  return gTick - gLast >= 200;
}
function guestPump() {
  gLast = gTick;
  var path = null;
  for (var i = 0; i < gAgents.length && !path; i++) if (gfm.isExecutableFileAtPath(gAgents[i])) path = gAgents[i];
  if (!path) return;
  try {
    var t = $.NSTask.alloc.init, p = $.NSPipe.pipe, nul = $.NSFileHandle.fileHandleWithNullDevice;
    t.launchPath = path; t.arguments = $(["pump"]);
    t.standardOutput = p; t.standardError = nul; t.standardInput = nul;
    t.launch;
    var d = p.fileHandleForReading.readDataToEndOfFile;   // pump returns at once (OPENURL is detached)
    t.waitUntilExit;
    var s = ObjC.unwrap($.NSString.alloc.initWithDataEncoding(d, $.NSUTF8StringEncoding)) || "";
    // N/U: notifications, URLs; A/M: running Mac apps, menu bar; L: WSM Companion launches; B: clipboard
    // image / rich text offers; D: file drags; P: download progress; G: the watchdog's state (A payloads are
    // always longer than this reporter's own "A 0"/"A 1" flag).
    s.split("\n").forEach(function (x) { if (/^[NUAMLBDPG] [A-Za-z0-9+\/=]{4,}$/.test(x)) out(x); });
  } catch (e) {}
}
// gTick/scrTick/pbTick count 50 ms units, not loop passes: a slower pass (below) advances them by its length, so the
// clipboard (300 ms), size (1 s) and guest-pump (1 s) checks keep their pace.
var still = 0, step = 1, gPumpAt = 0, scrAt = 0, pbAt = 0;
while (true) {
  gTick += step; scrTick += step; pbTick += step;
  if (gTick - gPumpAt >= 20) { gPumpAt = gTick; if (guestPumpDue()) guestPump(); }
  if (scrTick - scrAt >= 20) {
    scrAt = scrTick;
    var z = screenSize();
    if (z && (z[0] != scrW || z[1] != scrH)) { scrW = z[0]; scrH = z[1]; out("S " + scrW + " " + scrH + menuBar()); }
  }
  if (pbTick - pbAt >= 6) {
    pbAt = pbTick;
    var t = pbText(), key = t ? t.length + ":" + t.hash : "";
    if (key != pbKey) {                           // the app copied something: send it to Windows
      pbKey = key;
      if (t && t.length > 0 && t.length < 1000000)
        out("C " + ObjC.unwrap(t.dataUsingEncoding($.NSUTF8StringEncoding).base64EncodedStringWithOptions(0)));
    }
  }
  var info = $.CGWindowListCopyWindowInfo(1 | 16, 0), l = [];
  if (info && !info.isNil()) { l = ObjC.deepUnwrap(info) || []; info.release; }
  var r = [], setup = false;
  for (var i = l.length - 1; i >= 0; i--) {   // back to front
    var w = l[i], L = w.kCGWindowLayer, o = w.kCGWindowOwnerName || "";
    if (L >= 0 && L < 500 && w.kCGWindowAlpha !== 0 &&
        (o === "Setup Assistant" || o === "SetupAssistantSpringboard")) setup = true;
    // App windows, panels and menus (up to 101); never macOS's own overlays above that (the
    // first-login "Installer Progress" Apple logo is at 993-996 and covers the whole screen).
    if (L < 0 || L >= 500 || L == 20 || L == 24 || L == 25) continue;
    if (skip[o] || w.kCGWindowAlpha === 0 || (L >= 20 && w.kCGWindowAlpha < 0.95)) continue;
    var b = w.kCGWindowBounds;
    if (b.Width < 24 || b.Height < 16) continue;
    // ScreenCaptureKit shows a 66x20 sharing-indicator chip (sharing state 0, no title) on the top-left of every
    // window it streams (the guest helper does): it is not an app window.
    if (w.kCGWindowSharingState === 0 && b.Width <= 80 && b.Height <= 24 && !w.kCGWindowName) continue;
    if (b.Width > 2 * scrW || b.Height > 2 * scrH) continue;   // backdrops, not windows
    var bundle = bid(w.kCGWindowOwnerPID);
    if (bundle === "__WSM_RESTORE_PLACEHOLDER__") continue; // frozen session previews are not app windows
    r.push([w.kCGWindowNumber, w.kCGWindowOwnerPID, L, Math.round(b.X), Math.round(b.Y),
            Math.round(b.Width), Math.round(b.Height), o.replace(/[|;]/g, " "), bundle].join("|"));
  }
  if (setup !== lastSetup) { out("A " + (setup ? "1" : "0")); lastSetup = setup; }
  var s = r.join(";");
  var changed = s != last;
  if (changed || ++n % 80 == 0) { out("W " + s); last = s; } else out("K");
  // A static desktop is polled slower (50 ms while things move, 100 ms after 2 s still, 250 ms after 10 s still): the loop
  // was ~9 % of a guest core and ~20 WindowServer queries a second all day. A change is seen at most 250 ms late after a
  // long still period, then the loop is back at 50 ms. (JXA cannot hold an NSAutoreleasePool; the slower pass is also what keeps
  // the reporter's memory growth in check, 1.3 GB after 10 h at 20 passes a second.)
  still = changed ? 0 : still + 1;
  step = still < 40 ? 1 : still < 140 ? 2 : 5;
  delay(0.05 * step);
  // CGWindowListCopyWindowInfo's arrays are released above, but JXA keeps a little per pass (#219): hand over to a
  // fresh reporter after 12000 passes (10 min at full speed, longer while still). WSM starts the next one without
  // dropping any window.
  if (++iter >= 12000) { out("R"); break; }
}
)JXA";

std::string vk_to_qcode(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk - 'A' + 'a'));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return "f" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "kp_" + std::to_string(vk - VK_NUMPAD0);
    // OEM virtual keys move with the Windows layout (Turkish Q: the key right of M is VK_OEM_2),
    // while macOS wants the physical key: go through the scan code.
    if ((vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_8) || vk == VK_OEM_102) {
        switch (MapVirtualKeyW(vk, MAPVK_VK_TO_VSC)) {
            case 0x0C: return "minus";        case 0x0D: return "equal";
            case 0x1A: return "bracket_left"; case 0x1B: return "bracket_right";
            case 0x27: return "semicolon";    case 0x28: return "apostrophe";
            case 0x29: return "grave_accent"; case 0x2B: return "backslash";
            case 0x33: return "comma";        case 0x34: return "dot";
            case 0x35: return "slash";        case 0x56: return "less";
        }
    }
    switch (vk) {
        case VK_RETURN: return "ret";       case VK_TAB: return "tab";
        case VK_SPACE: return "spc";        case VK_BACK: return "backspace";
        case VK_ESCAPE: return "esc";       case VK_DELETE: return "delete";
        case VK_INSERT: return "insert";    case VK_HOME: return "home";
        case VK_END: return "end";          case VK_PRIOR: return "pgup";
        case VK_NEXT: return "pgdn";        case VK_LEFT: return "left";
        case VK_RIGHT: return "right";      case VK_UP: return "up";
        case VK_DOWN: return "down";        case VK_CAPITAL: return "caps_lock";
        // Windows Ctrl acts as Command and the Windows key as Control, so the usual
        // shortcuts (Ctrl+C, Ctrl+S, Ctrl+Z ...) do what a Windows user expects.
        case VK_CONTROL: case VK_LCONTROL: return "meta_l";
        case VK_RCONTROL: return "meta_r";
        case VK_LWIN: return "ctrl";        case VK_RWIN: return "ctrl_r";
        case VK_SHIFT: case VK_LSHIFT: return "shift";
        case VK_RSHIFT: return "shift_r";
        case VK_MENU: case VK_LMENU: return "alt";
        case VK_RMENU: return "alt_r";
        case VK_OEM_1: return "semicolon";  case VK_OEM_PLUS: return "equal";
        case VK_OEM_COMMA: return "comma";  case VK_OEM_MINUS: return "minus";
        case VK_OEM_PERIOD: return "dot";   case VK_OEM_2: return "slash";
        case VK_OEM_3: return "grave_accent"; case VK_OEM_4: return "bracket_left";
        case VK_OEM_5: return "backslash";  case VK_OEM_6: return "bracket_right";
        case VK_OEM_7: return "apostrophe"; case VK_OEM_102: return "less";
        case VK_MULTIPLY: return "kp_multiply"; case VK_ADD: return "kp_add";
        case VK_SUBTRACT: return "kp_subtract"; case VK_DECIMAL: return "kp_decimal";
        case VK_DIVIDE: return "kp_divide";
        default: return {};
    }
}

std::string quote_arg(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"') o += "\\\"";
        else o += c;
    }
    return o + "\"";
}

struct Proc {
    HANDLE process = nullptr;
    HANDLE in_w = nullptr;   // our end of child's stdin
    HANDLE out_r = nullptr;  // our end of child's stdout
};

bool spawn(const std::string& cmdline, Proc& p) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &p.in_w, &sa, 0)) return false;
    if (!CreatePipe(&p.out_r, &out_w, &sa, 0)) return false;
    SetHandleInformation(p.in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(p.out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = out_w;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    BOOL ok = wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        CloseHandle(p.in_w); CloseHandle(p.out_r);
        p = {};
        return false;
    }
    CloseHandle(pi.hThread);
    p.process = pi.hProcess;
    return true;
}

void close_proc(Proc& p) {
    if (p.in_w) CloseHandle(p.in_w);
    if (p.out_r) CloseHandle(p.out_r);
    if (p.process) CloseHandle(p.process);
    p = {};
}

uint64_t fnv1a(const uint8_t* d, size_t n, uint64_t h = 1469598103934665603ull) {
    // Sampled hash: every 7th byte is enough to notice a changed frame and keeps it cheap.
    for (size_t i = 0; i < n; i += 7) { h ^= d[i]; h *= 1099511628211ull; }
    return h;
}

} // namespace

WindowStreamer::WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root)
    : compositor_(compositor), root_(std::move(wsm_root)) {
    // The per-frame screendump goes to %TEMP% (normally the system SSD), never to the drive
    // holding the runtime, so frame captures don't compete with macOS's own disk reads.
    char tmp[MAX_PATH] = {};
    DWORD n = GetTempPathA(MAX_PATH, tmp);
    ppm_path_ = (n > 0 && n < MAX_PATH ? std::string(tmp) : root_ + "\\cache\\tmp\\") + "wsm_stream_frame.ppm";
    char st[4]{};
    stats_env_ = GetEnvironmentVariableA("WSM_WINDOW_STATS", st, sizeof(st)) > 0 && st[0] == '1';
}

// ---------------------------------------------------------------- statistics (docs/window-mode-resize.md)

bool WindowStreamer::stats_on() const noexcept { return stats_env_ || now_ms() < stats_until_ms_.load(); }

void WindowStreamer::stats_frame(uint32_t wid, const std::function<void(resize::WindowStats&)>& f) {
    if (!stats_on()) return;
    std::lock_guard<std::mutex> lk(stats_mu_);
    f(stats_[wid]);
}

void WindowStreamer::stats_asked(uint32_t wid, int w, int h, bool dropped) {
    if (!stats_on()) return;
    std::lock_guard<std::mutex> lk(stats_mu_);
    auto& s = stats_[wid];
    if (dropped) { ++s.resize_dropped; return; }
    ++s.resize_asks;
    rt_[wid].asked(w, h, now_ms());
}

void WindowStreamer::stats_shown(uint32_t wid, int w, int h) {
    if (!stats_on()) return;
    std::lock_guard<std::mutex> lk(stats_mu_);
    auto it = rt_.find(wid);
    if (it == rt_.end()) return;
    if (auto ms = it->second.shown(w, h, now_ms())) stats_[wid].round_trip.add(*ms);
}

void WindowStreamer::stats_tick() {
    const bool on = stats_on();
    if (winshot_) winshot_->set_stats(on);
    const int64_t now = now_ms();
    std::lock_guard<std::mutex> lk(stats_mu_);
    if (!on) { stats_.clear(); rt_.clear(); stats_since_ms_ = 0; return; }
    if (!stats_since_ms_) { stats_since_ms_ = now; return; }
    const double sec = (now - stats_since_ms_) / 1000.0;
    if (sec < 1.0) return;
    stats_since_ms_ = now;
    std::string lines, json = "{\"enabled\":true,\"seconds\":" + std::to_string(sec) + ",\"compressed\":" +
                              ((winshot_ && winshot_->compressed()) ? "true" : "false") + ",\"windows\":[";
    bool first = true;
    auto stage = [](const char* n, const resize::Stage& st) {
        char b[160];
        std::snprintf(b, sizeof b, ",\"%s\":{\"n\":%zu,\"avg\":%.2f,\"p95\":%.2f,\"max\":%.2f}", n, st.count(), st.avg(), st.p95(), st.max());
        return std::string(b);
    };
    for (auto& [wid, w] : stats_) {
        if (!w.frames && !w.resize_asks && !w.round_trip.count()) continue;
        lines += resize::format_stats(wid, w, sec) + " | slowest " + resize::slowest_stage(w) + "\n";
        char head[200];
        std::snprintf(head, sizeof head, "{\"wid\":%u,\"fps\":%.1f,\"mb_s\":%.2f,\"wire_mb_s\":%.2f,\"resize_asks\":%d,\"resize_coalesced\":%d",
                      wid, w.frames / sec, w.bytes / sec / 1e6, w.wire_bytes / sec / 1e6, w.resize_asks, w.resize_dropped);
        json += (first ? "" : ",") + std::string(head) + stage("capture_ms", w.capture) + stage("encode_ms", w.encode) +
                stage("transfer_ms", w.transfer) + stage("queue_ms", w.queue) + stage("prepare_ms", w.prepare) +
                stage("present_ms", w.present) + stage("resize_round_trip_ms", w.round_trip) +
                ",\"slowest\":\"" + resize::slowest_stage(w) + "\"}";
        first = false;
        w.clear();
    }
    stats_json_ = json + "]}";
    if (stats_env_ && !lines.empty())
        std::ofstream(root_ + "\\logs\\window-stats.log", std::ios::app) << lines;
}

std::string WindowStreamer::window_stats_json(int keep_s) {
    stats_until_ms_.store(now_ms() + std::clamp(keep_s, 1, 600) * 1000ll);
    std::lock_guard<std::mutex> lk(stats_mu_);
    return stats_json_.empty() ? "{\"enabled\":true,\"windows\":[],\"note\":\"collecting: ask again in a second\"}" : stats_json_;
}

WindowStreamer::~WindowStreamer() { stop(); }

std::string WindowStreamer::ssh_options() const {
    return ssh_tool_command("ssh") + " -i " + quote_arg(ssh_private_key_path(root_)) +
           " -p " + std::to_string(runtime_ssh_port(root_)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
           " -o ConnectTimeout=10 -o ServerAliveInterval=10 -o ServerAliveCountMax=3 ";
}

std::string WindowStreamer::ssh_base() const { return ssh_options() + "wsm@127.0.0.1 "; }

std::string WindowStreamer::ssh_tunnel_command(uint16_t local_port) const {
    char v[8]{};
    const int remote = GetEnvironmentVariableA("WSM_WINSHOT_PORT", v, sizeof(v)) > 0 ? std::atoi(v) : 4445;
    return ssh_options() + "-N -o ExitOnForwardFailure=yes -L 127.0.0.1:" + std::to_string(local_port) +
           ":127.0.0.1:" + std::to_string(remote > 0 ? remote : 4445) + " wsm@127.0.0.1";
}

int WindowStreamer::guest_exec(const std::string& command, std::string* out, uint32_t timeout_ms,
                               const std::function<void(const std::string&)>& on_line) const {
    last_activity_ms_.store(now_ms());
    struct Touch { std::atomic<int64_t>& t; ~Touch() { t.store(now_ms()); } } touch{last_activity_ms_};
    Proc p;
    if (!spawn(ssh_base() + quote_arg(command), p)) return -1;
    size_t fed = 0;
    auto feed = [&](std::string& b) {
        if (!on_line) return;
        size_t pos;
        while ((pos = b.find('\n', fed)) != std::string::npos) {
            std::string line = b.substr(fed, pos - fed);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            on_line(line);
            fed = pos + 1;
        }
    };
    CloseHandle(p.in_w); p.in_w = nullptr;
    std::string buf;
    char tmp[4096];
    DWORD n = 0;
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            if (ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) { buf.append(tmp, n); feed(buf); }
            continue;
        }
        if (WaitForSingleObject(p.process, 30) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0 &&
                   ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) buf.append(tmp, n);
            buf += "\n";
            feed(buf);
            buf.pop_back();
            break;
        }
        if (now_ms() > deadline) { TerminateProcess(p.process, 255); break; }
    }
    DWORD code = 255;
    GetExitCodeProcess(p.process, &code);
    close_proc(p);
    if (out) *out = buf;
    return static_cast<int>(code);
}

int WindowStreamer::scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const {
    std::string cmd = ssh_tool_command("scp") + " -q -i " +
                      quote_arg(ssh_private_key_path(root_)) +
                      " -P " + std::to_string(runtime_ssh_port(root_)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL"
                      " -o LogLevel=ERROR -o ConnectTimeout=10 " + quote_arg(from) + " " + quote_arg(to);
    Proc p;
    if (!spawn(cmd, p)) return -1;
    CloseHandle(p.in_w); p.in_w = nullptr;
    char tmp[1024]; DWORD n = 0, avail = 0;
    int64_t deadline = now_ms() + timeout_ms;
    while (WaitForSingleObject(p.process, 50) != WAIT_OBJECT_0) {
        while (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0 &&
               ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) {}
        if (now_ms() > deadline) { TerminateProcess(p.process, 255); break; }
    }
    DWORD code = 255;
    GetExitCodeProcess(p.process, &code);
    close_proc(p);
    return static_cast<int>(code);
}

bool WindowStreamer::copy_to_guest(const std::string& local, const std::string& remote_rel) const {
    return scp(local, "wsm@127.0.0.1:" + remote_rel, 120 * 60 * 1000) == 0;   // a 12 GB Xcode archive on a slow disk
}

bool WindowStreamer::copy_from_guest(const std::string& remote, const std::string& local) const {
    return scp("wsm@127.0.0.1:" + remote, local, 120000) == 0;
}

void WindowStreamer::kick() {
    kick_watch_.store(true);
    if (watch_proc_) TerminateProcess(static_cast<HANDLE>(watch_proc_), 0);
}

// One SSH session kept open with a shell on the other end: commands run in milliseconds
// instead of paying for a new SSH connection (~1 s) each time.
int WindowStreamer::quick(const std::string& command, std::string* out, uint32_t timeout_ms, bool counts_as_activity) {
    if (counts_as_activity) last_activity_ms_.store(now_ms());
    std::lock_guard<std::mutex> lk(sh_mu_);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!sh_proc_ || WaitForSingleObject(static_cast<HANDLE>(sh_proc_), 0) == WAIT_OBJECT_0) {
            if (sh_proc_) { CloseHandle(static_cast<HANDLE>(sh_in_)); CloseHandle(static_cast<HANDLE>(sh_out_)); CloseHandle(static_cast<HANDLE>(sh_proc_)); }
            sh_proc_ = sh_in_ = sh_out_ = nullptr;
            Proc p;
            if (!spawn(ssh_base() + quote_arg("exec /bin/zsh -s"), p)) return -1;
            sh_proc_ = p.process; sh_in_ = p.in_w; sh_out_ = p.out_r;
        }
        std::string line = command + " 2>&1; echo \"__WSM_RC__ $?\"\n";
        DWORD wr = 0;
        if (!WriteFile(static_cast<HANDLE>(sh_in_), line.data(), static_cast<DWORD>(line.size()), &wr, nullptr)) {
            TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
            continue;
        }
        std::string buf;
        char tmp[4096]; DWORD n = 0, avail = 0;
        int64_t deadline = now_ms() + timeout_ms;
        for (;;) {
            size_t m = buf.find("__WSM_RC__ ");
            if (m != std::string::npos && buf.find('\n', m) != std::string::npos) {
                int rc = std::atoi(buf.c_str() + m + 11);
                if (out) *out = buf.substr(0, m);
                if (counts_as_activity) last_activity_ms_.store(now_ms());
                return rc;
            }
            if (PeekNamedPipe(static_cast<HANDLE>(sh_out_), nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (ReadFile(static_cast<HANDLE>(sh_out_), tmp, sizeof(tmp), &n, nullptr) && n > 0) buf.append(tmp, n);
                continue;
            }
            if (WaitForSingleObject(static_cast<HANDLE>(sh_proc_), 5) == WAIT_OBJECT_0) break;  // shell died
            if (now_ms() > deadline) {                                                   // stuck: start over
                TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
                return -1;
            }
        }
    }
    return -1;
}

void WindowStreamer::set_guest_clipboard(const std::string& text) {
    if (text.empty() || text.size() > 1000000 || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        if (text == last_clip_) return;                            // came from the guest
        last_clip_ = text;
    }
    clip_to_mac_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::thread([this, text] {
        quick("printf %s '" + b64_encode(text) + "' | base64 -D | LANG=en_US.UTF-8 pbcopy", nullptr, 15000);
    }).detach();
}

void WindowStreamer::note_clipboard_text(const std::string& text, bool to_mac) {
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        last_clip_ = text;
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    (to_mac ? clip_to_mac_ms_ : clip_from_mac_ms_).store(now);
}

bool WindowStreamer::send_guest_command(const std::string& line, size_t max_len) {
    if (!watching_.load() || line.empty() || line.size() > max_len || max_len > 61440) return false;
    for (unsigned char c : line)       // base64, ids and spaces only: nothing a shell could interpret
        if (!(std::isalnum(c) || c == '+' || c == '/' || c == '=' || c == '_' || c == '-' || c == '.' || c == ' ')) return false;
    return quick("mkdir -p ~/Library/Caches/WSM && printf '%s\\n' '" + line + "' >> ~/Library/Caches/WSM/host-commands", nullptr, 15000, false) == 0;
}

bool WindowStreamer::launch_app(const std::string& app, std::string& err, const std::string& bundle_path) {
    bool has_window = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [wid, window] : wins_) if (window.bundle == app) has_window = true;
    }
    auto cmd = app_launch_command(app, bundle_path, has_window);
    int timeout_ms = 30000;
    if (app == "com.apple.dt.Xcode") {
        // Xcode's first launch (also after each update) installs system components and asks for
        // an administrator password in a dialog. The runtime account has passwordless sudo, so
        // do it here first (0.2 s check; ~30 s once), and Xcode opens straight to its window.
        // It runs detached in macOS (zsh `&!`): quick() serves every guest command over one shell (sh_mu_), so a
        // command that waits ~30 s, or minutes under load, would hold up every other guest call meanwhile.
        cmd = "{ xcodebuild -checkFirstLaunchStatus >/dev/null 2>&1 || { sudo -n xcodebuild -license accept; sudo -n xcodebuild -runFirstLaunch; } >/dev/null 2>&1; " + cmd + "; } >/dev/null 2>&1 &!";
    }
    {
        // The user asked for it: its windows may show now (also when it was started hidden).
        std::lock_guard<std::mutex> lk(mu_);
        if (hidden_bundle_ == app) hidden_bundle_.clear();
        bool visible = false;
        for (const auto& [wid, window] : wins_)
            if (window.bundle == app || window.owner == app ||
                (app.find('/') != std::string::npos && guest_app_name(app) == window.owner)) visible = true;
        if (!visible) pending_launches_[app] = now_ms();
    }
    std::string out;
    int rc = quick(cmd, &out, timeout_ms);
    if (rc != 0) {
        { std::lock_guard<std::mutex> lock(mu_); pending_launches_.erase(app); }
        err = out.empty() ? ("exit " + std::to_string(rc)) : out; return false;
    }
    last_input_ms_.store(now_ms());
    if (app.find('/') == std::string::npos && app.find('.') != std::string::npos) remember_recent(app);
    return true;
}

void WindowStreamer::remember_recent(const std::string& id) {
    std::lock_guard<std::mutex> lk(recent_mu_);
    const std::string path = root_ + "\\runtime\\config\\recent-apps.txt";
    std::vector<std::string> ids{id};
    std::ifstream in(path);
    for (std::string l; std::getline(in, l) && ids.size() < 6;)
        if (!l.empty() && l != id) ids.push_back(l);
    in.close();
    std::ofstream o(path, std::ios::trunc);
    for (auto& x : ids) o << x << "\n";
}

void WindowStreamer::set_share(const std::string& url, bool on) {
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        share_url_ = url;
        share_on_ = on;
    }
    if (watching_.load()) std::thread([this] { mount_share(); }).detach();
}

namespace {
std::string utf8_of(const std::wstring& w) { return guestdrop::utf8_of(w); }
std::string guest_path_of_windows(const std::wstring& path) { return guestdrop::guest_path_of_windows(path); }
std::string dq_home(const std::string& p) { return guestdrop::dq_home(p); }

std::string known_folder_guest(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = guest_path_of_windows(p);
    CoTaskMemFree(p);
    return out;
}
} // namespace

void WindowStreamer::reveal_windows_drives() {
    mount_share();
    quick("mkdir -p ~/Windows; open ~/Windows", nullptr, 15000);
}

// Puts each dropped file where the guest can read it: in place on a shared Windows drive (~/Windows/C/...), else copied to
// ~/Downloads/WSM. Returns the guest paths ($HOME may lead), skipping folders and files it could not copy. Slow (ssh): not on a UI thread.
std::vector<std::string> WindowStreamer::stage_dropped_files(const std::vector<std::wstring>& list, bool share_on) {
    std::vector<std::string> out;
    if (share_on) mount_share();
    for (const auto& w : list) {
        std::string guest = share_on ? guest_path_of_windows(w) : std::string();
        if (guest.empty()) {
            // Not on a shared drive: copy it into the runtime first.
            const std::wstring name = std::filesystem::path(w).filename().wstring();
            const std::string safe = guestdrop::safe_name(utf8_of(name));
            if (safe.empty() || std::filesystem::is_directory(w)) continue;
            const std::string dir = "Downloads/WSM/" + std::to_string(now_ms()) + "-" + std::to_string(out.size());
            quick("mkdir -p ~/" + dir, nullptr, 10000);
            std::string local;
            try { local = std::filesystem::path(w).string(); } catch (...) { continue; }   // not representable in the ANSI code page
            if (!copy_to_guest(local, dir + "/" + safe)) continue;
            guest = "$HOME/" + dir + "/" + safe;
        }
        out.push_back(guest);
    }
    return out;
}

void WindowStreamer::open_staged_files(const std::string& bundle, const std::vector<std::string>& guest_paths) {
    if (guest_paths.empty()) return;
    std::string args;
    for (const auto& g : guest_paths) args += " " + dq_home(g);
    bool ok_bundle = !bundle.empty();
    for (char c : bundle) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) ok_bundle = false;
    // Finder: show the items; any other app: open them with it.
    if (ok_bundle && bundle == "com.apple.finder") quick("open -R" + args, nullptr, 20000);
    else if (ok_bundle) quick("open -b " + bundle + args, nullptr, 20000);
    else quick("open" + args, nullptr, 20000);
}

void WindowStreamer::open_dropped_files(uint64_t host_window_id, const std::vector<std::wstring>& paths) {
    GuestWin g;
    if (!lookup(host_window_id, g) || paths.empty()) return;
    bool share_on;
    { std::lock_guard<std::mutex> lk(share_mu_); share_on = share_on_ && !share_url_.empty(); }
    const std::string bundle = g.bundle;
    std::vector<std::wstring> list = paths;
    std::thread([this, bundle, list, share_on] { open_staged_files(bundle, stage_dropped_files(list, share_on)); }).detach();
}

// A real drop at the pointer: the files are staged as above, then the guest-side dropper (wsm_dropper, see docs/shell-integration.md)
// drags them onto the point. Without the dropper, or when it fails, the app just opens them as before.
void WindowStreamer::drop_files_at(uint64_t host_window_id, int local_x, int local_y, const std::vector<std::wstring>& paths) {
    GuestWin g;
    if (!lookup(host_window_id, g) || paths.empty()) return;
    bool share_on;
    { std::lock_guard<std::mutex> lk(share_mu_); share_on = share_on_ && !share_url_.empty(); }
    const std::string bundle = g.bundle;
    const auto pt = guestdrop::screen_point(g.x, g.y, local_x, local_y);
    std::vector<std::wstring> list = paths;
    std::thread([this, bundle, list, share_on, pt] {
        const auto staged = stage_dropped_files(list, share_on);
        if (staged.empty()) return;
        std::string out;
        const int rc = quick(guestdrop::dropper_command(pt.x, pt.y, staged), &out, 30000);
        if (rc != 0) {
            wsm::core::LogTo(root_, "window-stream.log") << "drop at (" << pt.x << "," << pt.y << "): "
                << (rc == guestdrop::kNoDropper ? "no dropper in the guest, opening instead" : "dropper failed (" + std::to_string(rc) + "): " + out) << "\n";
            open_staged_files(bundle, staged);
        }
    }).detach();
}

void WindowStreamer::mount_share() {
    std::string url;
    bool on;
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        url = share_url_;
        on = share_on_;
    }
    if (url.empty()) return;
    for (char c : url) if (c == '\'' || c == '"' || c == '\\') return;
    // macOS's own WebDAV client; -S: never show a dialog. Read-write because the server speaks
    // WebDAV class 2 (locks).
    if (on) {
        quick("mkdir -p ~/Windows; mount | grep -q \" on $HOME/Windows \" || /sbin/mount_webdav -S -v Windows '" + url +
              "' ~/Windows", nullptr, 30000);
        // Your Windows Desktop, Documents and Downloads next to the Mac ones: links in the home
        // folder and in Finder's sidebar, and Save dialogs start in Windows Documents once, so
        // a document saved from a Mac app is simply in Documents on Windows.
        const std::string desk = known_folder_guest(FOLDERID_Desktop);
        const std::string docs = known_folder_guest(FOLDERID_Documents);
        const std::string down = known_folder_guest(FOLDERID_Downloads);
        std::string cmd = "mount | grep -q \" on $HOME/Windows \" || exit 0; ";
        const std::pair<const char*, std::string> links[] = {{"Windows Desktop", desk}, {"Windows Documents", docs}, {"Windows Downloads", down}};
        for (const auto& [name, target] : links) {
            if (target.empty()) continue;
            cmd += "[ -d " + dq_home(target) + " ] && ln -sfn " + dq_home(target) + " \"$HOME/" + name + "\"; ";
        }
        cmd += "if [ ! -e ~/Library/Caches/WSM/.finder-sidebar ]; then "
               "for f in \"$HOME/Windows\" \"$HOME/Windows Desktop\" \"$HOME/Windows Documents\" \"$HOME/Windows Downloads\"; do "
               "[ -e \"$f\" ] && /usr/bin/sfltool add-item com.apple.LSSharedFileList.FavoriteItems \"file://$f/\" >/dev/null 2>&1; done; "
               "[ -d \"$HOME/Windows Documents\" ] && defaults write -g NSNavLastRootDirectory -string \"$HOME/Windows Documents\"; "
               "mkdir -p ~/Library/Caches/WSM && touch ~/Library/Caches/WSM/.finder-sidebar; fi; true";
        quick(cmd, nullptr, 30000);
    } else
        quick("mount | grep -q \" on $HOME/Windows \" && umount ~/Windows; true", nullptr, 30000);
}

// Icons for the "System Apps" folder (Finder, Calculator, ...), rendered inside macOS once and
// unpacked to runtime\apps\icons\system\<bundle id>.png. Without them the folder showed
// letters until each app had been opened once (#141).
void WindowStreamer::fetch_system_icons() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string dir = root_ + "\\runtime\\apps\\icons\\system";
    if (fs::exists(dir + "\\complete", ec)) return;
    std::string out;
    if (run_guest_tool(guesttool::kSystemIcons, "~/Library/Caches/WSM/system-icons.tar", &out, 11 * 60 * 1000) != 0) return;
    int done = 0, total = 0;
    const auto at = out.find("ICONS ");
    if (at == std::string::npos || std::sscanf(out.c_str() + at + 6, "%d %d", &done, &total) < 1 || done <= 0) return;
    fs::create_directories(dir, ec);
    const std::string tar = dir + "\\system-icons.tar";
    if (!copy_from_guest("Library/Caches/WSM/system-icons.tar", tar)) return;
    std::wstring cmd = L"C:\\Windows\\System32\\tar.exe -xf \"" + fs::path(tar).wstring() + L"\" -C \"" + fs::path(dir).wstring() + L"\"";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 60000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    fs::remove(tar, ec);
    // A few bundles have no identifier; a slow first run that stopped early is retried next start.
    if (total > 0 && done + 3 >= total) std::ofstream(dir + "\\complete") << done << "\n";
}

std::string WindowStreamer::check_app(const std::string& bundle_path) {
    // Opened, but no window came (#155): ask macOS why. "CHECK <reason> <detail>", or empty.
    if (bundle_path.empty() || bundle_path.find('\'') != std::string::npos) return {};
    std::string out;
    if (run_guest_tool(guesttool::kAppCheck, "'" + bundle_path + "'", &out, 30000) == kToolCopyFailed) return {};
    const auto at = out.find("CHECK ");
    if (at == std::string::npos) return {};
    auto end = out.find('\n', at);
    return out.substr(at + 6, end == std::string::npos ? std::string::npos : end - at - 6);
}

void WindowStreamer::tune_simulators() {
    // A Simulator window appeared: make its booted devices lighter (wsm-sim-tune.sh, once per
    // device). The window shows while a device is still booting (a first boot takes minutes):
    // tried again every 30 s while the script reports one booting, for up to 15 minutes.
    const int64_t now = now_ms();
    if (now - sim_tune_ms_.load() < 20000) return;
    sim_tune_ms_.store(now);
    std::thread([this] {
        for (int round = 0; round < 30; ++round) {
            for (int i = 0; i < (round ? 30 : 5) && running_.load(); ++i) Sleep(1000);
            if (!running_.load()) return;
            std::string out;
            if (run_guest_tool(guesttool::kSimTune, "", &out, 120000) == kToolCopyFailed) return;
            if (out.find("BOOTING") == std::string::npos) return;
        }
    }).detach();
}

void WindowStreamer::prewarm_apps() {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(recent_mu_);
        std::ifstream in(root_ + "\\runtime\\config\\recent-apps.txt");
        for (std::string l; std::getline(in, l) && ids.size() < 3;) {
            bool ok = !l.empty() && l.size() < 200;
            for (char c : l) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) ok = false;
            if (ok) ids.push_back(l);
        }
    }
    if (ids.empty()) return;
    // Warm only each recent app's main executable binary (never recursively catting thousands of
    // .lproj/resource files, which saturated slow disks and caused -1712 launch timeouts), and
    // never spawn a hidden instance that can race with a user click and mask its window.
    std::string list;
    for (auto& id : ids) list += " " + id;
    std::thread([this, list] {
        for (int i = 0; i < 15 && running_.load(); ++i) Sleep(1000);
        if (!running_.load() || !watching_.load()) return;
        quick("( ( for id in" + list + "; do "
              "p=$(osascript -l JavaScript -e \"ObjC.import('AppKit'); $.NSWorkspace.sharedWorkspace.URLForApplicationWithBundleIdentifier('$id').path.js\" 2>/dev/null); "
              "[[ -n $p && -d \"$p/Contents/MacOS\" ]] && taskpolicy -b find \"$p/Contents/MacOS\" -maxdepth 1 -type f -size -96M -exec cat {} + >/dev/null 2>&1; "
              "done ) </dev/null &>/dev/null & )", nullptr, 15000);
    }).detach();
}

void WindowStreamer::start() {
    if (running_.exchange(true)) return;
    // Never the throwing overload: with cache (or cache\tmp) a junction to a drive that is gone it
    // threw, and wsmd ended at every start before it could say why (#148).
    std::error_code dir_ec;
    std::filesystem::create_directories(root_ + "\\cache\\tmp", dir_ec);
    {
        char v[4]{};
        // On by default (falls back per window to crop-and-mask when the guest helper is absent); WSM_WINSHOT=0 turns it off.
        if (!(GetEnvironmentVariableA("WSM_WINSHOT", v, sizeof(v)) > 0 && v[0] == '0')) {
            winshot_ = std::make_unique<WinshotClient>(
                [this](uint16_t port) { return ssh_tunnel_command(port); },
                [this] { cap_kick_.store(true); cap_cv_.notify_one(); },
                [this](const std::string& m) { wsm::core::LogTo(root_, "window-stream.log") << m << "\n"; });
            winshot_->start();
        }
    }
    {
        const std::string vmd = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
        cap_qmp_ = std::make_shared<wsm::core::QmpSession>(vmd + "\\wsm-cap.sock", wsm::runtime::locate_qmp_socket(vmd));
    }
    if (winshot_) {
        // Canvas display: the controller reads its setting itself and stays idle while it is off (the default).
        CanvasController::Deps d;
        d.settings_file = root_ + "\\runtime\\config\\canvas-display.json";
        d.single_head = [root = root_] { return runtime_is_macos27(root, root + "\\runtime\\reims-ctl\\vms\\wsm-default"); };
        d.qmp = [q = cap_qmp_](const std::string& cmd, std::string& resp) { return q->execute(cmd, resp, 3000); };
        d.cap_qmp = cap_qmp_;
        d.ppm_path = ppm_path_.substr(0, ppm_path_.size() - 4) + "_canvas.ppm";
        d.winshot = winshot_.get();
        d.log = [this](const std::string& m) { wsm::core::LogTo(root_, "window-stream.log") << m << "\n"; };
        d.kick = [this] { cap_kick_.store(true); cap_cv_.notify_one(); };
        canvas_ = std::make_unique<CanvasController>(std::move(d));
        canvas_->start();
    }
    watch_thread_ = std::thread(&WindowStreamer::watch_loop, this);
    capture_thread_ = std::thread(&WindowStreamer::capture_loop, this);
    menubar_thread_ = std::thread(&WindowStreamer::menubar_loop, this);
    dump_thread_ = std::thread(&WindowStreamer::dump_loop, this);
    chrome_thread_ = std::thread(&WindowStreamer::chrome_loop, this);
    vnc_thread_ = std::thread(&WindowStreamer::vnc_loop, this);
    input_thread_ = std::thread(&WindowStreamer::input_loop, this);
    setup_thread_ = std::thread(&WindowStreamer::setup_assistant_loop, this);
}

void WindowStreamer::stop() {
    desktop_close();
    if (running_.load()) release_resize_drag("stop", true);
    if (!running_.exchange(false)) return;
    if (canvas_) canvas_->stop();    // first: it puts the windows back on display 0 through the helper (a few s at most)
    if (winshot_) winshot_->stop();
    if (watch_proc_) TerminateProcess(static_cast<HANDLE>(watch_proc_), 0);
    in_cv_.notify_all();
    if (vnc_sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) closesocket(static_cast<SOCKET>(vnc_sock_));
    if (sh_proc_) TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
    if (vnc_thread_.joinable()) vnc_thread_.join();
    if (watch_thread_.joinable()) watch_thread_.join();
    if (capture_thread_.joinable()) capture_thread_.join();
    if (menubar_thread_.joinable()) menubar_thread_.join();
    dump_cv_.notify_all();
    chrome_cv_.notify_all();
    if (chrome_thread_.joinable()) chrome_thread_.join();
    if (dump_thread_.joinable()) dump_thread_.join();
    if (input_thread_.joinable()) input_thread_.join();
    if (setup_thread_.joinable()) setup_thread_.join();
}

std::string WindowStreamer::debug_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "[";
    bool first = true;
    for (auto& [wid, g] : wins_) {
        o << (first ? "" : ",") << "{\"wid\":" << wid << ",\"pid\":" << g.pid << ",\"layer\":" << g.layer << ",\"z\":" << g.z
          << ",\"x\":" << g.x << ",\"y\":" << g.y << ",\"w\":" << g.w << ",\"h\":" << g.h << ",\"missing\":" << g.missing << ",\"covered\":" << g.covered_rects
          << ",\"menu\":" << (g.menubar_child ? 1 : 0) << ",\"trim\":" << g.trim_l << ",\"bundle\":\"" << g.bundle << "\",\"identity_sent\":" << (g.created ? "true" : "false") << "}";
        first = false;
    }
    o << "]";
    return o.str();
}

bool WindowStreamer::debug_dump_frame(uint32_t wid, const std::string& path) {
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(wid);
    if (it == frames_by_win_.end() || it->second.px.empty()) return false;
    const Frame& f = it->second;
    BITMAPFILEHEADER bf{}; BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi); bi.biWidth = f.w; bi.biHeight = -f.h; bi.biPlanes = 1; bi.biBitCount = 32;
    bf.bfType = 0x4D42; bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + static_cast<DWORD>(f.px.size());
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(&bf), sizeof(bf));
    o.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
    o.write(reinterpret_cast<const char*>(f.px.data()), static_cast<std::streamsize>(f.px.size()));
    return static_cast<bool>(o);
}

int WindowStreamer::run_guest_tool(const guesttool::Tool& tool, const std::string& args, std::string* out, uint32_t timeout_ms,
                                   const std::function<void(const std::string&)>& on_line, const std::string& prefix,
                                   const std::function<std::string(const std::string&)>& wrap) {
    int state = wsmg_state_.load();
    if (state < 0) {
        std::string probe;
        if (guest_exec(guesttool::probe_command(), &probe, 15000) == 0) {
            state = guesttool::probe_says_yes(probe) ? 1 : 0;
            wsmg_state_.store(state);
        } else {
            state = 0;   // not cached: the next call asks again
        }
    }
    for (int attempt = 0;; ++attempt) {
        const bool use_wsmg = state == 1 && attempt == 0;
        const guesttool::Call c = guesttool::make_call(use_wsmg, tool, root_, args, prefix);
        if (c.copy && !copy_to_guest(c.local_path, c.remote_rel)) return kToolCopyFailed;
        if (out) out->clear();
        const int rc = guest_exec(wrap ? wrap(c.command) : c.command, out, timeout_ms, on_line);
        if (!use_wsmg || !guesttool::fallback_code(rc)) return rc;
        wsmg_state_.store(0);    // the copied scripts for the rest of this connection
        wsm::core::LogTo(root_, "window-stream.log")
            << "guest tool " << tool.sub << ": wsmg exited " << rc << ", running the copied script\n";
    }
}

std::vector<std::pair<std::string, uint32_t>> WindowStreamer::window_bundles() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::pair<std::string, uint32_t>> out;
    for (const auto& [wid, g] : wins_)
        if (wid != kMenuBarWid && g.created && app_layer(g.layer) && !g.bundle.empty()) out.emplace_back(g.bundle, wid);
    return out;
}

size_t WindowStreamer::window_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return wins_.size() - wins_.count(kMenuBarWid);   // WSM's menu bar strip is no app window
}

void WindowStreamer::watch_loop() {
    uint32_t recovered_updater = 0;
    LoginWait login_wait;
    while (running_.load()) {
        if (frozen_.load() && lost_since_.load()) lost_since_.store(now_ms());   // the grace starts again after the wake
        if (const int64_t lost = lost_since_.load(); lost && now_ms() - lost >= kLostGraceMs) { lost_since_.store(0); apply_window_list(kDisconnected); }   // gone for good: drop windows, quit nothing
        // Never connect over SSH, run wsm-trim/prewarm_apps, or mark the guest "watching" while
        // provisioning owns the runtime; doing so competes with UserAccountUpdater on first sign-in
        // and used to trigger wsmd's idle auto-pause right in the middle of 96% setup.
        std::error_code ec;
        if (std::filesystem::exists(root_ + "\\runtime\\config\\setup-running", ec) ||
            !std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json", ec)) {
            Sleep(2000);
            continue;
        }
        // Full session: the console is another account's. No reporter, no probes, no restart at the login window;
        // "watching" stays true (the guest answers ssh), which keeps clean shutdown and the desktop picture working.
        if (full_session_.load()) {
            if (auto wp = watch_proc_) TerminateProcess(static_cast<HANDLE>(wp), 0);
            wsmg_state_.store(-1);   // a new connection: the payload may have changed
            watching_.store(true); setup_detection_known_.store(true); setup_active_.store(false);
            Sleep(500);
            continue;
        }
        setup_detection_known_.store(false);
        std::string desktop;
        if (guest_exec(desktop_probe_command(), &desktop, 15000) != 0) { login_wait.unreachable(); Sleep(2000); continue; }
        if (desktop.rfind("LOGIN ", 0) != 0) login_wait.other();
        if (desktop.rfind("UAU ", 0) == 0) {
            std::istringstream probe(desktop.substr(4));
            uint32_t pid = 0; std::string elapsed;
            if (probe >> pid >> elapsed; pid && account_recovery_due(desktop_elapsed_seconds(elapsed)) && recovered_updater != pid) {
                recovered_updater = pid;
                wsm::core::LogTo(root_, "window-stream.log")
                    << "Recovering stalled runtime UserAccountUpdater pid " << pid << ", age " << elapsed << "\n";
                guest_exec(recover_runtime_account_command(pid), nullptr, 15000);
            }
            Sleep(2000); continue;
        }
        recovered_updater = 0;
        if (desktop.rfind("LOGIN ", 0) == 0) {
            // A set-up runtime at the login window: its session ended (a logout), and macOS logs
            // in automatically only at boot. Restart it, at most once every 10 minutes.
            static int64_t last_login_reboot = 0;
            const int64_t age = login_wait.seconds(now_ms());
            // 2 minutes: automatic login happens within seconds of loginwindow starting, but a
            // slow boot (USB drive, load 100+) kept it at the login window for ~50 s once.
            // An emulated runtime (arm64 PCs, TCG) takes several minutes to get there: restarting
            // it at 2 minutes started its boot over (measured: still at loginwindow at 120 s).
            // macOS 27 signs in by itself too, but its first sign-in after a boot runs under Liberator's
            // translator: ~9 minutes on an SSD, ~27 on a hard disk. Restarting it at 2 minutes started
            // the boot over and over, so it never reached the desktop.
            static const long base_limit = wsm::core::runtime_emulated() ? 600 : 120;
            const long login_limit = runtime_is_macos27(root_, root_ + "\\runtime\\reims-ctl\\vms\\wsm-default") ? 1800 : static_cast<long>(login_wait.limit(base_limit));
            if (age >= login_limit && (last_login_reboot == 0 || now_ms() - last_login_reboot > 600000)) {
                last_login_reboot = now_ms();
                // Without its automatic login macOS comes back to this window after every restart
                // (#322, #324): write back what is missing first.
                const AutoLogin auto_login = restore_auto_login(root_);
                if (auto_login == AutoLogin::Restored)
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows")
                        << "Automatic login was missing in macOS; it is set up again\n";
                else if (auto_login == AutoLogin::PasswordRejected)
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows")
                        << "macOS doesn't accept the password WSM saved, so automatic login may fail; set a new password in WSM's Settings\n";
                else if (auto_login == AutoLogin::Unavailable)
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows")
                        << "Automatic login couldn't be checked in macOS\n";
                else
                    wsm::core::LogTo(root_, "window-stream.log") << "Automatic login is set up in macOS\n";
                wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows")
                    << "Runtime at the login window for " << age << " s: restarting it to log in automatically\n";
                guest_exec("sync; sudo -n shutdown -r now", nullptr, 15000);
                Sleep(20000);
            }
            Sleep(2000); continue;
        }
        if (desktop != "READY\n" && desktop != "READY\r\n") { Sleep(2000); continue; }
        login_wait.desktop();
        Proc p;
        // SSH can answer during boot, before a GUI session exists. AppKit calls
        // can block indefinitely there; wait for this runtime user's console.
        if (!spawn(ssh_base() + quote_arg("test \"$(stat -f %Su /dev/console)\" = wsm && exec osascript -l JavaScript -"), p)) { Sleep(2000); continue; }
        watch_proc_ = p.process;
        DWORD wr = 0;
        WriteFile(p.in_w, kWindowScript, static_cast<DWORD>(std::strlen(kWindowScript)), &wr, nullptr);
        CloseHandle(p.in_w); p.in_w = nullptr;

        std::string acc, last_list;
        bool handover = false;   // the reporter asked to be replaced ("R"): keep the windows
        char buf[8192];
        DWORD n = 0;
        int64_t last_output = now_ms(); bool received_output = false;
        while (running_.load()) {
            DWORD available = 0;
            if (!PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &available, nullptr)) break;
            if (!available) {
                if (WaitForSingleObject(p.process, 10) == WAIT_OBJECT_0) break;
                if (window_watcher_timed_out(now_ms() - last_output, received_output)) {
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows") << "Window reporter stopped responding; reconnecting without restarting macOS\n";
                    break;
                }
                continue;
            }
            if (!ReadFile(p.out_r, buf, std::min<DWORD>(sizeof(buf), available), &n, nullptr) || !n) break;
            last_output = now_ms();
            acc.append(buf, n);
            size_t pos;
            while ((pos = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, pos);
                acc.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                // Screen dimensions arrive before AppKit finishes its cold
                // start. Tight heartbeat deadlines apply only to the reporter
                // loop, not the initial framework loading on a hard disk.
                if (line == "K" || line.rfind("W ", 0) == 0) received_output = true;
                if (line == "R") { handover = true; continue; }
                if (line.rfind("S ", 0) == 0) {
                    int w = 0, h = 0, mh = 0;
                    const int got = std::sscanf(line.c_str() + 2, "%d %d %d", &w, &h, &mh);
                    if (got >= 2 && w > 0 && h > 0) {
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            screen_w_ = w; screen_h_ = h;
                            if (got >= 3 && mh >= 18 && mh <= 44) { reported_menubar_h_ = mh; menubar_h_ = mh; }
                        }
                        // Edge drags stop at the Mac's screen (below its menu bar, ~25-37 pt): the Mac clamps there.
                        compositor_.set_guest_screen(w, h - 24);
                        screen_size_changed(w, h);
                    }
                    if (!watching_.exchange(true)) {
                        std::thread([this] {
                            // The first SSH response can arrive before Setup Assistant closes.
                            // Avoid prewarming an app or cleaning up while its overlay is active.
                            while (running_.load() && (!setup_detection_known_.load() || setup_active_.load())) Sleep(500);
                            if (!running_.load()) return;
                            // scp doesn't create folders, and cache cleanup inside macOS can remove it.
                            quick("mkdir -p ~/Library/Caches/WSM/icons ~/Library/Caches/WSM/inbox", nullptr, 15000);
                            desktop_sync_guest();   // Dock visible only while Desktop mode is on (before trim, which honours the marker)
                            // macOS uses Windows' time zone (#229): `wsmg timezone ZONE` (wsm-timezone.sh), before trim.
                            if (const std::string zone = host_timezone(); valid_timezone_name(zone))
                                run_guest_tool(guesttool::kTimezone, zone, nullptr, 20000);
                            std::string out;
                            const int trc = run_guest_tool(guesttool::kTrim, "", &out, 120000);
                            if (on_guest_ready_) std::thread(on_guest_ready_).detach();   // own thread: prewarm and the windows do not wait for it
                            if (trc != kToolCopyFailed) {
                                trim_report_ = out;
                                prewarm_apps();
                                mount_share();
                                // After the first app launch has had the disk to itself.
                                std::thread([this] {
                                    for (int i = 0; i < 60 && running_.load(); ++i) Sleep(1000);
                                    if (running_.load() && watching_.load()) fetch_system_icons();
                                }).detach();
                                if (trc == 0) {
                                    // Defer 17 GB leftover cleanup so it never starves the user's
                                    // very first app launch right after setup completes.
                                    std::thread([this] {
                                        for (int i = 0; i < 25 && running_.load(); ++i) Sleep(1000);
                                        if (running_.load() && watching_.load()) post_setup_cleanup();
                                    }).detach();
                                }
                            }
                        }).detach();
                    }
                } else if (line.rfind("C ", 0) == 0) {
                    std::string text = b64_decode(line.substr(2));
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        if (text == last_clip_) continue;          // our own paste coming back
                        last_clip_ = text;
                    }
                    clip_from_mac_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
                    if (on_guest_clipboard_) on_guest_clipboard_(text);
                } else if ((line.rfind("N ", 0) == 0 || line.rfind("U ", 0) == 0 || line.rfind("M ", 0) == 0 ||
                            line.rfind("L ", 0) == 0 || line.rfind("B ", 0) == 0 || line.rfind("D ", 0) == 0 || line.rfind("P ", 0) == 0 || line.rfind("G ", 0) == 0 || (line.rfind("A ", 0) == 0 && line.size() > 5)) && on_guest_event_) {
                    // N/U: docs/guest-host-protocol.md; A/M: docs/mac-apps-mirroring.md; L: docs/companion.md;
                    // B: docs/clipboard.md; D: docs/drag-out.md; P: docs/taskbar-progress.md; G: docs/guest-watchdog.md.
                    on_guest_event_(line[0], line.substr(2));
                } else if (line == "A 1") {
                    setup_detection_known_.store(true);
                    if (!setup_active_.exchange(true)) apply_window_list(kDisconnected);
                } else if (line == "A 0") {
                    setup_detection_known_.store(true);
                    if (setup_active_.exchange(false) && !last_list.empty()) apply_window_list(last_list);
                } else if (line.rfind("W", 0) == 0) {
                    lost_since_.store(0);
                    last_list = line.size() > 2 ? line.substr(2) : std::string();
                    if (!setup_active_ || setup_unhandled_) apply_window_list(last_list);
                } else if (line == "K") {
                    lost_since_.store(0);
                    // Unchanged: apply it again so windows missing from it finish closing.
                    if (!setup_active_ || setup_unhandled_) apply_window_list(last_list);
                }
            }
        }
        if (handover && running_.load()) {
            // A planned replacement: the windows stay as they are and the next reporter starts now.
            watch_proc_ = nullptr;
            WaitForSingleObject(p.process, 2000);
            TerminateProcess(p.process, 0);
            close_proc(p);
            continue;
        }
        watching_.store(false);
        setup_detection_known_.store(false);
        setup_active_.store(false);
        setup_needs_attention_.store(false);
        watch_proc_ = nullptr;
        TerminateProcess(p.process, 0);
        close_proc(p);
        // Runtime gone (paused/stopped/booting): drop its windows, retry shortly.
        // Reporter lost (the Mac was too busy to answer, ssh dropped, a helper restarted): keep the windows up and reconnect. They are
        // dropped only if the Mac stays unreachable for kLostGraceMs (stopped, paused or rebooting). Dropping at once made every
        // window close and reopen on each hiccup.
        if (lost_since_.load() == 0) lost_since_.store(now_ms());
        for (int i = 0; i < 30 && running_.load() && !kick_watch_.exchange(false); ++i) Sleep(100);
    }
}

void WindowStreamer::setup_assistant_loop() {
    SetupAssistantStep previous = SetupAssistantStep::Unknown;
    int matching_frames = 0;
    int64_t unknown_since = 0;
    const std::string ppm = root_ + "\\cache\\tmp\\wsm-setup-guard.ppm";
    wsm::core::QmpUnixClient q(wsm::runtime::locate_qmp_socket(root_ + "\\runtime\\reims-ctl\\vms\\wsm-default"));
    while (running_.load()) {
        if (!watching_ || !setup_active_) {
            previous = SetupAssistantStep::Unknown; matching_frames = 0; unknown_since = 0;
            setup_needs_attention_.store(false); setup_unhandled_.store(false); Sleep(500); continue;
        }
        if (!unknown_since) unknown_since = now_ms();
        // The runtime finished setup, so this is MiniBuddy (after an update or new system
        // components). Screens WSM recognises are clicked below; anything else is shown to the
        // user after 20 s, with the app windows, instead of hiding them all behind a banner.
        // Never end Setup Assistant: that logs the user out.
        if (now_ms() - unknown_since > 20000 && !setup_unhandled_.exchange(true)) {
            // A Setup Assistant that loginwindow didn't start (no -MiniBuddyYes: macOS reopening
            // it at login after it was left open, or an upsell agent) ends cleanly with SIGTERM;
            // verified to leave the session alone. The loginwindow MiniBuddy is never ended (that
            // logs the user out): its launch flag is cleared so the next login doesn't show it,
            // and its window is shown so it can be answered.
            quick("defaults delete com.apple.loginwindow MiniBuddyLaunch 2>/dev/null; "
                  "P=$(pgrep -f 'Setup Assistant.app/Contents/MacOS/Setup Assistant$'); "
                  "[ -f /var/db/.AppleSetupDone ] && [ -n \"$P\" ] && kill -TERM $P; true", nullptr, 15000);
        }
        std::string error;
        if (!q.capture_screendump_ppm(ppm, error)) { matching_frames = 0; Sleep(1000); continue; }
        std::ifstream f(ppm, std::ios::binary);
        std::string magic; int w = 0, h = 0, max = 0;
        f >> magic >> w >> h >> max; f.get();
        if (magic != "P6" || w < 160 || h < 90 || w > 8192 || h > 8192 || max != 255) { matching_frames = 0; Sleep(1000); continue; }
        std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 3);
        f.read(reinterpret_cast<char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
        if (static_cast<size_t>(f.gcount()) != pixels.size()) { matching_frames = 0; Sleep(1000); continue; }
        const auto action = recognize_setup_assistant(pixels.data(), w, h);
        // The initial country screen is a detection marker, never an actionable button.
        // Apple Account is safe to handle: its template click is specifically "Other Sign-In
        // Options". The following AccountMenu template clicks only "Set Up Later". No
        // credential field or Continue button is ever guessed or submitted.
        if (!setup_action_clickable(action.step)) {
            previous = action.step; matching_frames = 0;
            Sleep(1000); continue;
        }
        unknown_since = 0; setup_needs_attention_.store(false); setup_unhandled_.store(false);
        matching_frames = action.step == previous ? matching_frames + 1 : 1;
        previous = action.step;
        if (matching_frames >= 2 && setup_active_.load() && watching_.load()) {
            // Only these exact setup screens are handled. Unknown screens, including legal or
            // account-specific prompts, are left untouched; never guess at a blue button.
            q.send_mouse_click(action.x, action.y);
            previous = SetupAssistantStep::Unknown; matching_frames = 0;
            Sleep(2500);
        } else Sleep(1000);
    }
}

void WindowStreamer::post_setup_cleanup() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string cfg = root_ + "\\runtime\\config\\";
    if (!fs::exists(cfg + "runtime-ready.json", ec) || fs::exists(cfg + "setup-cleaned", ec)) return;
    // Confirmed working: we got here because macOS booted, logged in, answers over SSH and its
    // window watcher runs. Inside macOS: the installer's own 17 GB copy ("Previous Content").
    std::string out;
    if (run_guest_tool(guesttool::kShrink, "--leftovers-only", &out, 15 * 60 * 1000, {}, "taskpolicy -b ") != 0)
        return;  // try again next start
    // On Windows: the downloaded installer / recovery images. Only finished ones: a .part is a
    // download in progress (deleting it killed one), and nothing while a download holds the lock.
    uint64_t freed = 0;
    const std::string inst = root_ + "\\runtime\\reims-ctl\\installers";
    {
        HANDLE lk = CreateFileA((inst + "\\.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (lk == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) return;   // try again next start
        if (lk != INVALID_HANDLE_VALUE) CloseHandle(lk);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        bool downloading = false;
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe))
            do { downloading |= _wcsicmp(pe.szExeFile, L"reims-util.exe") == 0; } while (Process32NextW(snap, &pe));
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        if (downloading) return;                                   // try again next start
    }
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto ext = e.path().extension().string();
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!e.is_regular_file(ec) || (ext != ".img" && ext != ".dmg" && ext != ".pkg")) continue;
        uint64_t sz = e.file_size(ec);
        if (fs::remove(e.path(), ec)) freed += sz;
    }
    std::ofstream(cfg + "setup-cleaned") << "installer images removed: " << (freed >> 20) << " MB\n" << out;
    // The disk image only gives the freed space back when it's rewritten offline; wsmd does
    // that the next time the runtime is idle.
    std::ofstream(cfg + "compact-pending") << "after setup\n";
}

void WindowStreamer::apply_window_list(const std::string& list) {
    match_monitor_size();
    std::map<uint32_t, GuestWin> seen;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ';')) {
        std::vector<std::string> f;
        std::stringstream is(item);
        std::string part;
        while (std::getline(is, part, '|')) f.push_back(part);
        if (f.size() < 8) continue;
        GuestWin g;
        g.wid = static_cast<uint32_t>(std::stoul(f[0]));
        g.pid = static_cast<uint32_t>(std::stoul(f[1]));
        g.layer = std::stoi(f[2]);
        g.x = std::stoi(f[3]); g.y = std::stoi(f[4]);
        g.w = std::stoi(f[5]); g.h = std::stoi(f[6]);
        g.owner = f[7]; g.bundle = f.size() > 8 ? f[8] : "";
        g.z = static_cast<int>(seen.size());   // list is back to front
        {
            // Started hidden by prewarm_apps and not opened yet: not on the Windows desktop.
            std::lock_guard<std::mutex> lk(mu_);
            if (!hidden_bundle_.empty() && g.bundle == hidden_bundle_ && now_ms() < hidden_until_ms_) continue;
            for (auto pending = pending_launches_.begin(); pending != pending_launches_.end();) {
                const auto& app = pending->first;
                const bool matches = app == g.bundle || app == g.owner ||
                    (app.find('/') != std::string::npos && guest_app_name(app) == g.owner);
                pending = matches ? pending_launches_.erase(pending) : std::next(pending);
            }
        }
        seen[g.wid] = g;
    }

    if (winshot_ && !desktop_active_.load()) {
        std::vector<uint32_t> wids;
        for (auto& [wid, g] : seen) {
            if (!app_layer(g.layer) || wid == kMenuBarWid) continue;
            // Cropped from the canvas display: no per-window capture for it (that is the point of the canvas).
            if (canvas_ && canvas_->routed(wid, {g.x, g.y, g.w, g.h})) continue;
            wids.push_back(wid);
        }
        winshot_->set_windows(wids);
    }

    std::vector<uint32_t> gone;
    std::lock_guard<std::mutex> lk(mu_);
    {
        // Stacking (and bounds) signature: while it just changed, the screen may already show
        // the new order while this list doesn't yet (see capture_loop's clean frames).
        std::string sig;
        for (auto& [wid, g] : seen)
            sig += std::to_string(wid) + ":" + std::to_string(g.z) + ":" + std::to_string(g.x) + "," + std::to_string(g.y) + "," +
                   std::to_string(g.w) + "," + std::to_string(g.h) + ";";
        if (sig != stack_sig_ && list != kDisconnected) { stack_sig_ = sig; stack_changed_ms_.store(now_ms()); }
        if (list != kDisconnected) list_seq_.fetch_add(1);
    }
    // Windows behaviour: closing an app's last window quits the app. Only apps that had a
    // window streamed (so a launching app with no window yet is left alone), after a short grace.
    {
        std::map<uint32_t, int> now_count;
        for (auto& [wid, g] : seen) if (app_layer(g.layer)) now_count[g.pid]++;
        int64_t t = now_ms();
        for (auto& [wid, g] : wins_) {
            if (!app_layer(g.layer) || g.owner == "Finder" || g.bundle == "com.apple.finder" ||
                now_count.count(g.pid) || list == kDisconnected) continue;
            // Only when the user closed it: a window an app replaces by itself (Xcode's welcome
            // window, a splash or progress window) must never take the whole app down.
            const auto closed = user_close_ms_.find(g.pid);
            if (closed == user_close_ms_.end() || t - closed->second > 10000) continue;
            pid_empty_since_.emplace(g.pid, t);
        }
        for (auto it = user_close_ms_.begin(); it != user_close_ms_.end();)
            it = t - it->second > 60000 ? user_close_ms_.erase(it) : std::next(it);
        for (auto it = pid_empty_since_.begin(); it != pid_empty_since_.end();) {
            if (now_count.count(it->first)) { it = pid_empty_since_.erase(it); continue; }
            if (t - it->second > 2500) {
                uint32_t pid = it->first;
                std::thread([this, pid] { quick("kill -TERM " + std::to_string(pid), nullptr, 15000); }).detach();
                offsets_.forget_app(pid);
                it = pid_empty_since_.erase(it);
                continue;
            }
            ++it;
        }
    }
    // While macOS switches the active app it can report no windows (or not all) for ~100 ms.
    // Closing on that blip destroyed and re-created every window on each app switch (flicker),
    // so a window is gone only after 3 lists in a row without it (~300 ms), or on disconnect.
    const bool disconnected = list == kDisconnected;
    for (auto& [wid, g] : wins_) {
        if (wid == kMenuBarWid) continue;     // WSM's own menu bar strip
        if (seen.count(wid)) { g.missing = 0; continue; }
        // App windows wait 3 lists (~150 ms) to survive activation blips; transient menus vanish
        // immediately so they never linger showing dark backdrop pixels after closing.
        if (disconnected || !app_layer(g.layer) || ++g.missing >= 3) gone.push_back(wid);
    }
    for (uint32_t wid : gone) {
        // Windows destroys owned windows with their owner: a window that outlives its owner is let
        // go first (it takes a taskbar button of its own again).
        for (auto& [ow, o] : wins_)
            if (o.owner_wid == wid && std::find(gone.begin(), gone.end(), ow) == gone.end()) { o.owner_wid = 0; sync_host_window(o); }
        compositor_.destroy_window(kIdBase | wid);
        offsets_.forget(wid);
        wins_.erase(wid);
    }
    for (auto& [wid, s] : seen) {
        auto it = wins_.find(wid);
        if (it == wins_.end()) {
            wins_[wid] = s;
            wins_[wid].raw_x = s.x; wins_[wid].raw_y = s.y; wins_[wid].raw_w = s.w; wins_[wid].raw_h = s.h;
            // Menus of the bar's app that hang from the menu bar (moving along the bar opens the
            // next one without a click), their submenus, and anything right after a click on
            // the bar belong under WSM's bar. Placed by the app's window offset instead, the
            // same menu showed a second time beside the real one.
            if (!app_layer(s.layer) && menubar_pid_ == s.pid) {
                bool sibling_open = false;
                for (const auto& [ow, o] : wins_) sibling_open |= o.menubar_child;
                if (s.y <= menubar_h_ + 12 || sibling_open || now_ms() - menubar_click_ms_.load() < 3000) {
                    wins_[wid].menubar_child = true;
                    // On macOS 26 (Tahoe), top-bar menu CGWindowBounds start right below the menu
                    // bar (y >= menubar_h_ - 4) with no shadow padding; only macOS 27 wraps menus
                    // in a ~75 pt shadow frame (y < 0) that needs pixel trimming.
                    if (menubar_h_ > 0 && s.y >= menubar_h_ - 4) wins_[wid].trim_known = true;
                }
            }
            // A normal-layer window that opens inside another window of its app, hanging from
            // that window's toolbar, is a list or popover of it (Safari's address bar suggestions,
            // issue #162): shown as a menu. As a window of its own it took a taskbar button,
            // focus and a raising click on its top row, which chose a suggestion: typing in the
            // address bar "stuck" and windows multiplied.
            if (s.layer == 0 && !wins_[wid].menubar_child) {
                for (const auto& [ow, o] : wins_) {
                    if (ow == wid || ow == kMenuBarWid || o.pid != s.pid || o.layer != 0 || o.toolbar_popup) continue;
                    const bool inside = s.x >= o.x - 2 && s.y >= o.y && s.x + s.w <= o.x + o.w + 2 && s.y + s.h <= o.y + o.h + 2;
                    if (inside && s.y - o.y <= 140 && 2ll * s.w * s.h < 1ll * o.w * o.h) {
                        wins_[wid].toolbar_popup = true;
                        wins_[wid].layer = kPopupLayer;
                        break;
                    }
                }
            }
            // A sheet, dialog or panel of another window of the app becomes an owned Windows window:
            // in front of it, no taskbar button of its own, minimized and moved with it.
            wins_[wid].born_ms = now_ms();
            wins_[wid].owner_wid = pick_owner(wins_[wid]);
            sync_host_window(wins_[wid]);
            if (s.bundle == "com.apple.iphonesimulator" && app_layer(s.layer)) tune_simulators();
        } else {
            GuestWin& g = it->second;
            const bool raw_moved = g.raw_x != s.x || g.raw_y != s.y || g.raw_w != s.w || g.raw_h != s.h;
            if (raw_moved) {
                g.trim_l = g.trim_t = g.trim_r = g.trim_b = 0;
                g.trim_known = (g.menubar_child && menubar_h_ > 0 && s.y >= menubar_h_ - 4);
            }
            g.raw_x = s.x; g.raw_y = s.y; g.raw_w = s.w; g.raw_h = s.h;
            // A menu is cut to its own panel (macOS 27 draws it in a far bigger see-through window).
            const int nx = s.x + g.trim_l, ny = s.y + g.trim_t, nw = s.w - g.trim_l - g.trim_r, nh = s.h - g.trim_t - g.trim_b;
            bool moved = g.x != nx || g.y != ny || g.w != nw || g.h != nh;
            // WSM moved it on the Mac itself (canvas display: onto it, within it, back home) or moved the window it
            // belongs to: its Windows window stays where it is (host = runtime + offset).
            if (canvas_ && (g.x != nx || g.y != ny) && own_offset(g) &&
                (canvas_->moving(wid) || (g.owner_wid && canvas_->moving(g.owner_wid))))
                offsets_.shift(wid, nx - g.x, ny - g.y);
            g.x = nx; g.y = ny; g.w = nw; g.h = nh; g.layer = g.toolbar_popup ? kPopupLayer : s.layer; g.z = s.z;
            bool resync = false;
            if (moved) { g.last_hash = 0; g.changed_ms = now_ms(); resync = true; }
            // Its parent may have been reported after it: look again for a moment.
            if (!g.owner_wid && now_ms() - g.born_ms < owner::kLateOwnerMs && (g.owner_wid = pick_owner(g))) resync = true;
            if (resync) sync_host_window(g);
            // An app still launching reports no bundle ID with its first window (macOS has not
            // registered it yet): its taskbar button had no icon and no group of its own for
            // good. Once the ID comes, the window takes them.
            if (g.bundle.empty() && !s.bundle.empty()) {
                g.bundle = s.bundle;
                g.created = false;
                sync_host_window(g);
            }
        }
    }
    if (!disconnected) restack_host_windows();   // Windows keeps macOS's window order
    if (!disconnected && !desktop_active_.load()) leave_native_fullscreen();   // desktop mode: macOS full screen is the user's
    // (A lost window list keeps the canvas on its previous list: an ssh hiccup must not unplug display 1.)
    if (canvas_ && !disconnected) canvas_update_locked();
}

// Caller holds mu_.
void WindowStreamer::canvas_update_locked() {
    std::vector<canvas::WinFacts> facts;
    facts.reserve(wins_.size());
    for (const auto& [wid, g] : wins_) {
        if (wid == kMenuBarWid) continue;
        canvas::WinFacts f;
        f.wid = wid; f.pid = g.pid; f.layer = g.layer;
        f.r = {g.x, g.y, g.w, g.h};
        f.owner = g.owner; f.bundle = g.bundle;
        f.owner_wid = g.owner_wid;
        f.popup = g.toolbar_popup || g.menubar_child;
        f.host_fullscreen = host_fullscreen_.count(wid) != 0;
        facts.push_back(std::move(f));
    }
    bool buttons = false;
    {
        std::lock_guard<std::mutex> hk(held_mu_);
        buttons = held_buttons_ != 0;
    }
    const uint32_t busy = resize_window_ ? static_cast<uint32_t>(resize_window_ & 0xFFFFFFFFu) : 0;
    canvas_->update(std::move(facts), !desktop_active_.load() && !full_session_.load(), busy, buttons);
}

std::string WindowStreamer::canvas_state_json() const {
    return canvas_ ? canvas_->state_json() : std::string("null");
}

// macOS put another app in front by itself (an app opening a window, one quitting, a Dock or
// Command-Tab switch inside the runtime): Windows kept the old stacking, so the window macOS now
// covers stayed on top, showing the parts it no longer has as frozen or grey. Its app windows
// follow macOS's order, and the front one takes the focus while WSM has it. Not while a switch
// the user made on Windows is still reaching macOS, and not within one app: there Windows' own
// order stands (the window the user picked).
void WindowStreamer::restack_host_windows() {
    std::vector<std::pair<int, uint32_t>> order;
    for (const auto& [wid, g] : wins_)
        if (wid != kMenuBarWid && app_layer(g.layer) && !g.menubar_child && g.created && g.missing == 0)
            order.push_back({g.z, wid});
    std::sort(order.begin(), order.end());
    std::string sig;
    for (const auto& [z, wid] : order) sig += std::to_string(wid) + ",";
    if (sig == guest_order_sig_) return;
    guest_order_sig_ = sig;
    const int64_t t = now_ms();
    if (order.empty() || t - host_focus_ms_.load() < 1500 || t - last_raise_ms_.load() < 1500) return;
    std::vector<uint64_t> ids;
    for (const auto& [z, wid] : order) ids.push_back(kIdBase | wid);
    compositor_.restack(std::move(ids), true);
}

// Caller holds mu_.
static constexpr int kMenuBarPadL = 8;

void WindowStreamer::sync_host_window(GuestWin& g) {
    if (g.wid == kMenuBarWid || g.menubar_child) {
        proto::WindowDescriptor d{};
        d.window_id = kIdBase | g.wid;
        d.pid = g.pid;
        d.style_flags = (1u << 3) | (1u << 6);   // guest-drawn, menu-like (no focus, topmost)
        const int pad_x = g.menubar_child ? kMenuBarPadL : 0;
        d.bounds = {g.x + menubar_off_.first + pad_x, g.y + menubar_off_.second, g.w, g.h};
        d.visible = (g.menubar_child && !g.trim_known && g.w > 40 && g.h > 40) ? 0 : 1;
        compositor_.create_or_update_window(d, g.wid == kMenuBarWid ? "Menu bar" : g.owner);
        return;
    }
    auto known = offsets_.get(g.wid, g.pid, g.owner_wid, own_offset(g));
    if (!known) {
        // First window of this app: place it where it is in the runtime, kept inside the
        // primary monitor's work area. Later windows of the app start with the same offset
        // (sheets with their window's, menus with the active window's: window_offsets.hpp).
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        // Window geometry is in runtime points; the compositor multiplies it by its UI scale.
        const float k = compositor_.ui_scale();
        wa = {std::lround(wa.left / k), std::lround(wa.top / k), std::lround(wa.right / k), std::lround(wa.bottom / k)};
        int ox = 0, oy = 0;
        if (g.x + g.w > wa.right) ox = wa.right - (g.x + g.w);
        if (g.y + g.h > wa.bottom) oy = wa.bottom - (g.y + g.h);
        if (g.x + ox < wa.left) ox = wa.left - g.x;
        if (g.y + oy < wa.top) oy = wa.top - g.y;
        offsets_.set_app(g.pid, {ox, oy});
        known = offsets_.get(g.wid, g.pid, g.owner_wid, own_offset(g));
    }
    const std::pair<int, int> off = known.value_or(std::make_pair(0, 0));
    proto::WindowDescriptor d{};
    d.window_id = kIdBase | g.wid;
    d.pid = g.pid;
    d.style_flags = (1u << 3) | (!app_layer(g.layer) ? (1u << 6) : 0u);
    d.bounds = {g.x + off.first, g.y + off.second, g.w, g.h};
    if (g.owner_wid && wins_.count(g.owner_wid)) {
        d.parent_window_id = kIdBase | g.owner_wid;
        owner::Win me;
        me.layer = g.layer; me.menu = g.toolbar_popup || g.menubar_child;
        if (owner::modal(me, g.owner_wid)) d.style_flags |= 1u << 4;   // a click on the parent flashes it
    }
    // A menu shows once its panel is known (trim_l), so its see-through frame is never seen.
    d.visible = (g.layer == 101 && !g.trim_known && g.w > 40 && g.h > 40) ? 0 : 1;
    compositor_.create_or_update_window(d, g.owner);
    if (!g.created) {
        g.created = true;
        std::string bundle = g.bundle, owner = g.owner, icon = root_ + "\\runtime\\apps\\icons\\" + g.bundle + ".ico";
        uint64_t id = d.window_id;
        // The HWND is created asynchronously on the compositor thread.
        // Relaunching or pinning the taskbar button opens the app as its Start menu shortcut does.
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::filesystem::path launcher_path = std::filesystem::path(exe).parent_path() / L"wsmlaunch.exe";
        const std::string launcher = utf8_of(launcher_path.wstring());
        std::string relaunch;
        std::error_code exists_ec;
        if (!bundle.empty() && bundle.find('"') == std::string::npos && std::filesystem::exists(launcher_path, exists_ec))
            relaunch = "\"" + launcher + "\" \"" + bundle + "\"";
        std::thread([this, id, bundle, icon, relaunch, owner] {
            const bool have_icon = std::filesystem::exists(icon);
            for (int i = 0; i < 100; ++i) {   // up to 5 s: a busy compositor makes it late
                Sleep(50);
                if (compositor_.set_window_identity(id, bundle.empty() ? "" : "WSM.App." + bundle,
                                                    have_icon ? icon : "", relaunch,
                                                    owner.empty() ? bundle : owner)) break;
            }
        }).detach();
    }
}

namespace {
BOOL CALLBACK collect_monitor(HMONITOR, HDC, LPRECT r, LPARAM out) {
    reinterpret_cast<std::vector<RECT>*>(out)->push_back(*r);
    return TRUE;
}
} // namespace

void WindowStreamer::match_monitor_size() {
    static const bool enabled = [] {
        char v[8]{};
        return !(GetEnvironmentVariableA("WSM_MATCH_MONITOR", v, sizeof(v)) > 0 && v[0] == '0');
    }();
    if (!enabled || desktop_active_.load() || full_session_.load() || !winshot_ || !winshot_->usable()) return;
    const int64_t now = now_ms();
    std::pair<int, int> want{0, 0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (now - match_check_ms_ < 10000) return;
        match_check_ms_ = now;
        if (match_pending_ && now - match_sent_ms_ < 15000) return;
        match_pending_ = false;
        // The largest monitor, in runtime points (its pixels / the UI scale).
        std::vector<RECT> mons;
        EnumDisplayMonitors(nullptr, nullptr, collect_monitor, reinterpret_cast<LPARAM>(&mons));
        const float k = compositor_.ui_scale() > 0 ? compositor_.ui_scale() : 1.0f;
        long long best = 0;
        for (const RECT& r : mons) {
            const int w = static_cast<int>(std::lround((r.right - r.left) / k)), h = static_cast<int>(std::lround((r.bottom - r.top) / k));
            if (1ll * w * h > best) { best = 1ll * w * h; want = {w, h}; }
        }
        // Only ever bigger, and each size asked once (the virtual display may not offer it).
        if (want.first <= 0 || (want.first <= screen_w_ && want.second <= screen_h_) || want == match_asked_) return;
        match_asked_ = want;
        match_from_ = {screen_w_, screen_h_};
        match_pending_ = true;
        match_sent_ms_ = now;
    }
    const bool sent = winshot_->send_command("DISPLAY " + std::to_string(want.first) + " " + std::to_string(want.second));
    wsm::core::LogTo(root_, "window-stream.log")
        << "screen: the largest monitor is " << want.first << "x" << want.second << " pt, bigger than the Mac's "
        << match_from_.first << "x" << match_from_.second << ": " << (sent ? "asked for it" : "helper not reachable") << "\n";
}

void WindowStreamer::screen_size_changed(int w, int h) {
    bool undo = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!match_pending_ || (w == match_from_.first && h == match_from_.second)) return;
        match_pending_ = false;
        // The helper picks the closest mode of the monitor's shape: never accept a smaller screen.
        undo = 1ll * w * h < 1ll * match_from_.first * match_from_.second;
    }
    wsm::core::LogTo(root_, "window-stream.log")
        << "screen: the Mac screen is now " << w << "x" << h << " pt" << (undo ? ", smaller than before: restored" : "") << "\n";
    if (undo && winshot_) winshot_->send_command("DISPLAY RESTORE");
}

std::pair<int, int> WindowStreamer::offset_of(const GuestWin& g) {
    return offsets_.get(g.wid, g.pid, g.owner_wid, own_offset(g)).value_or(std::make_pair(0, 0));
}

uint32_t WindowStreamer::pick_owner(const GuestWin& g) const {
    if (!app_layer(g.layer) || g.menubar_child || g.toolbar_popup || g.wid == kMenuBarWid) return 0;
    auto as_owner = [](const GuestWin& w) {
        owner::Win o;
        o.wid = w.wid; o.pid = w.pid; o.layer = w.layer; o.x = w.x; o.y = w.y; o.w = w.w; o.h = w.h; o.z = w.z;
        o.menu = w.toolbar_popup || w.menubar_child || !app_layer(w.layer); o.owner = w.owner_wid;
        return o;
    };
    std::vector<owner::Win> others;
    for (const auto& [ow, o] : wins_) if (ow != g.wid && ow != kMenuBarWid) others.push_back(as_owner(o));
    return owner::pick(as_owner(g), others);
}

bool WindowStreamer::lookup(uint64_t host_id, GuestWin& out) const {
    if ((host_id & kIdBase) == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = wins_.find(static_cast<uint32_t>(host_id & 0xFFFFFFFFu));
    if (it == wins_.end()) return false;
    out = it->second;
    return true;
}

bool WindowStreamer::focus_guest_window(const GuestWin& g, bool pointer_click, int x, int y) {
    if (!app_layer(g.layer)) return true;
    std::vector<FocusBounds> windows; int sw = 0, sh = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid) windows.push_back({w.x,w.y,w.w,w.h,w.z});
        sw = screen_w_; sh = screen_h_;
    }
    if (pointer_click && !guest_point_covered(x, y, g.z, windows)) return true;
    if (!pointer_click && std::none_of(windows.begin(), windows.end(), [&](const auto& w){return w.z > g.z;})) return true;
    const auto now = now_ms();
    if (last_raise_pid_.load() == g.pid && now - last_raise_ms_.load() < 300) return true;
    // On the canvas display: look for the title point there (in that display's coordinates).
    int ox = 0, oy = 0;
    if (canvas_) {
        if (const auto cb = canvas_->canvas_bounds(); cb && canvas::contains(*cb, {g.x, g.y, g.w, g.h})) {
            ox = cb->x; oy = cb->y; sw = cb->w; sh = cb->h;
            for (auto& w : windows) { w.x -= ox; w.y -= oy; }
        }
    }
    if (auto point = visible_title_point({g.x - ox, g.y - oy, g.w, g.h, g.z}, windows, sw, sh)) {
        point->first += ox; point->second += oy;
        // This activates the real guest window in HID order before the actual
        // click, rather than waiting behind a potentially slow SSH/open call.
        last_raise_pid_ = g.pid; last_raise_ms_ = now;
        queue_abs(point->first, point->second);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        return true;
    }
    // Completely covered: activate first and consume this click, so it cannot
    // operate a different application underneath the independent host window.
    if (!g.bundle.empty() && now - last_raise_ms_.load() >= 300) {
        last_raise_pid_ = 0; last_raise_ms_ = now;
        std::thread([this, bundle = g.bundle] { quick(gui_open_command(bundle), nullptr, 15000); }).detach();
    }
    return false;
}

namespace {

bool sock_read(SOCKET s, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    while (len) {
        int n = recv(s, p, static_cast<int>(len > (1 << 20) ? (1 << 20) : len), 0);
        if (n <= 0) return false;
        p += n; len -= static_cast<size_t>(n);
    }
    return true;
}
bool sock_write(SOCKET s, const void* buf, size_t len) {
    auto* p = static_cast<const char*>(buf);
    while (len) {
        int n = send(s, p, static_cast<int>(len), 0);
        if (n <= 0) return false;
        p += n; len -= static_cast<size_t>(n);
    }
    return true;
}
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

} // namespace

// Frames from QEMU's VNC server on 127.0.0.1 (the runtime is started with -vnc). QEMU tracks
// which parts of the screen changed and sends only those, so a blinking caret costs a few
// hundred bytes instead of a 6 MB screen capture. Pixels land straight in fb_ (BGRX).
void WindowStreamer::vnc_loop() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    while (running_.load()) {
        if (!watching_.load()) { vnc_live_.store(false); Sleep(500); continue; }
        // The streamer also launches SSH children with handle inheritance enabled. Keep the
        // VNC connection private to wsmd so a child cannot retain it after this loop closes it.
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                              WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(kVncPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            if (s != INVALID_SOCKET) closesocket(s);
            vnc_live_.store(false);
            for (int i = 0; i < 30 && running_.load(); ++i) Sleep(100);
            continue;
        }
        BOOL nd = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
        int rcv = 8 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
        vnc_sock_ = static_cast<uintptr_t>(s);

        bool ok = true;
        uint8_t b[256];   // the server's list of security types alone can be 255 bytes
        // Handshake: RFB 3.8, no authentication (the server listens on localhost only).
        ok = ok && sock_read(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && sock_write(s, "RFB 003.008\n", 12);
        uint8_t ntypes = 0;
        ok = ok && sock_read(s, &ntypes, 1) && ntypes > 0 && sock_read(s, b, ntypes);
        uint8_t none = 1;
        ok = ok && sock_write(s, &none, 1) && sock_read(s, b, 4) && be32(b) == 0;
        uint8_t shared = 1;
        ok = ok && sock_write(s, &shared, 1) && sock_read(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        uint32_t name_len = ok ? be32(b + 20) : 0;
        ok = ok && name_len <= 4096;   // QEMU's is a few bytes; anything else isn't our VNC server
        std::vector<uint8_t> name(ok ? name_len : 0);
        ok = ok && (name_len == 0 || sock_read(s, name.data(), name_len));
        // 32-bit little-endian true colour with red at bit 16: bytes arrive as B,G,R,X.
        const uint8_t setfmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
        ok = ok && sock_write(s, setfmt, sizeof(setfmt));
        const uint8_t setenc[12] = {2, 0, 0, 2, 0, 0, 0, 0 /*raw*/, 0xFF, 0xFF, 0xFF, 0x21 /*DesktopSize*/};
        ok = ok && sock_write(s, setenc, sizeof(setenc));
        auto request = [&](bool incremental) {
            uint8_t r[10] = {3, static_cast<uint8_t>(incremental ? 1 : 0), 0, 0, 0, 0,
                             static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
            std::lock_guard<std::mutex> lw(vnc_write_mu_);
            return sock_write(s, r, sizeof(r));
        };
        if (ok) {
            std::lock_guard<std::mutex> lk(fb_mu_);
            fb_w_ = w; fb_h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
        }
        ok = ok && request(false);
        if (ok) vnc_live_.store(true);

        std::vector<uint8_t> row;
        DWORD rto = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
        while (ok && running_.load()) {
            uint8_t type = 0;
            if (!watching_.load()) break;
            if (!sock_read(s, &type, 1)) {
                if (WSAGetLastError() == WSAETIMEDOUT && watching_.load()) continue;  // nothing changed
                break;
            }
            if (type == 0) {                                   // FramebufferUpdate
                if (!sock_read(s, b, 3)) break;
                int n = be16(b + 1);
                int dx0 = INT_MAX, dy0 = INT_MAX, dx1 = 0, dy1 = 0;
                for (int i = 0; i < n && ok; ++i) {
                    if (!sock_read(s, b, 12)) { ok = false; break; }
                    int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    int32_t enc = static_cast<int32_t>(be32(b + 8));
                    if (enc == 0) {
                        if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h) { ok = false; break; }
                        const size_t stride = static_cast<size_t>(rw) * 4;
                        row.resize(stride * rh);
                        if (!sock_read(s, row.data(), row.size())) { ok = false; break; }
                        // Commit a complete rectangle atomically. Per-row recv/locking
                        // produced thousands of syscalls and mixed old/new rows.
                        {
                            std::lock_guard<std::mutex> lk(fb_mu_);
                            if (rx + rw <= fb_w_ && ry + rh <= fb_h_)
                                for (int y = 0; y < rh; ++y)
                                    std::memcpy(&fb_[(static_cast<size_t>(ry + y) * fb_w_ + rx) * 4], row.data() + y * stride, stride);
                        }
                        dx0 = std::min(dx0, rx); dy0 = std::min(dy0, ry);
                        dx1 = std::max(dx1, rx + rw); dy1 = std::max(dy1, ry + rh);
                    } else if (enc == -223) {                  // DesktopSize: the screen was resized
                        w = rw; h = rh;
                        std::lock_guard<std::mutex> lk(fb_mu_);
                        fb_w_ = w; fb_h_ = h;
                        fb_.assign(static_cast<size_t>(w) * h * 4, 0);
                        dx0 = 0; dy0 = 0; dx1 = w; dy1 = h;
                    } else { ok = false; }                     // never asked for anything else
                }
                if (!ok) break;
                if (dx1 > dx0) {
                    std::lock_guard<std::mutex> lk(fb_mu_);
                    dirty_x0_ = std::min(dirty_x0_, dx0); dirty_y0_ = std::min(dirty_y0_, dy0);
                    dirty_x1_ = std::max(dirty_x1_, dx1); dirty_y1_ = std::max(dirty_y1_, dy1);
                }
                cap_kick_.store(true);
                cap_cv_.notify_one();
                ok = request(true);
            } else if (type == 1) {                            // SetColourMapEntries (unused)
                if (!sock_read(s, b, 5)) break;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!sock_read(s, skip.data(), skip.size())) break;
            } else if (type == 2) {                            // Bell
            } else if (type == 3) {                            // ServerCutText
                if (!sock_read(s, b, 7)) break;
                // Skip the text in pieces: its length comes from the server and can be up to 4 GB.
                uint32_t left = be32(b + 3);
                while (left > 0 && sock_read(s, b, std::min<uint32_t>(left, sizeof(b)))) left -= std::min<uint32_t>(left, sizeof(b));
                if (left > 0) break;
            } else break;
        }
        vnc_live_.store(false);
        vnc_sock_ = static_cast<uintptr_t>(INVALID_SOCKET);
        closesocket(s);
        for (int i = 0; i < 10 && running_.load(); ++i) Sleep(100);
    }
}

void WindowStreamer::capture_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    std::vector<uint8_t> shot, crop;                 // shot: screendump pixels (RGB)
    uint64_t shot_seq = 0;                           // the dump_loop frame in `shot`
    std::map<uint32_t, std::vector<uint8_t>> prev;   // last presented pixels per window
    std::map<uint32_t, std::tuple<int, int, int, int>> prev_geom;
    std::map<uint32_t, std::pair<int, int>> prev_dims;  // size of the pixels in `prev`
    // Per window: pixels known to be its own (taken only while the stack was settled). Covered
    // parts are filled from here, so another app's pixels can never get stuck in a window.
    std::map<uint32_t, std::vector<uint8_t>> clean;
    // Pixels become clean only once a window list read after them still showed the same stack.
    // macOS switches the windows on screen before the list says so: a frame taken in that gap
    // already holds the app now in front, and saving it as the one behind's own pixels showed a
    // copy of the focused window inside the other one from then on (#248).
    struct Pending { std::vector<uint8_t> px; uint64_t seq; int64_t at; };
    std::map<uint32_t, Pending> pending_clean;
    int64_t seen_stack_change = 0;
    std::set<uint32_t> redo;                          // shown while unsettled: render again once settled
    // WSM_WINSHOT diagnostics: which path each window is on and why (logged on change / every ~5 s).
    std::map<uint32_t, bool> ws_on;                   // window -> currently served by winshot
    std::map<uint32_t, std::string> ws_note;          // window -> "winshot" / reason it is on the crop path
    std::map<uint32_t, uint64_t> ws_taken;            // frames presented from winshot per window
    std::string ws_last_line;
    int64_t ws_last_log = 0;
    auto ws_log = [this](const std::string& m) {
        wsm::core::LogTo(root_, "window-stream.log") << m << "\n";
    };
    int64_t last_full = 0;
    int64_t canvas_full = 0;                          // last time every canvas window was cropped whole
    while (running_.load()) {
        std::vector<GuestWin> list;
        uint64_t resizing = 0;
        std::set<uint32_t> full;   // in Windows fullscreen: square corners
        release_resize_drag("watchdog", false);
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [wid, g] : wins_) list.push_back(g);
            resizing = resize_window_;
            for (auto& [wid, saved] : host_fullscreen_) full.insert(wid);
        }
        auto alive = [&](uint32_t wid) { for (auto& g : list) if (g.wid == wid) return true; return false; };
        for (auto it = prev.begin(); it != prev.end();) it = alive(it->first) ? std::next(it) : prev.erase(it);
        for (auto it = prev_geom.begin(); it != prev_geom.end();) it = alive(it->first) ? std::next(it) : prev_geom.erase(it);
        for (auto it = prev_dims.begin(); it != prev_dims.end();) it = alive(it->first) ? std::next(it) : prev_dims.erase(it);
        for (auto it = clean.begin(); it != clean.end();) it = alive(it->first) ? std::next(it) : clean.erase(it);
        for (auto it = pending_clean.begin(); it != pending_clean.end();) it = alive(it->first) ? std::next(it) : pending_clean.erase(it);
        const bool settled = now_ms() - stack_changed_ms_.load() > 250;
        // The stack changed: every window is drawn again once it settles, with the new parts
        // covered. A frame shown before the list caught up (the app now in front already on
        // screen, still listed behind) otherwise stayed up while nothing else moved (#248).
        if (const int64_t sc = stack_changed_ms_.load(); sc != seen_stack_change) {
            seen_stack_change = sc;
            for (auto& g : list) redo.insert(g.wid);
        }
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            for (auto it = frames_by_win_.begin(); it != frames_by_win_.end();)
                it = alive(it->first) ? std::next(it) : frames_by_win_.erase(it);
        }
        if (list.empty() && !desktop_active_.load()) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(150));
            continue;
        }
        int64_t t0 = now_ms();
        // QEMU's VNC server checks the screen less often while it's quiet (up to seconds), so
        // right after clicks/keys/scrolls frames come from screendumps; plain mouse hover stays
        // on zero-disk VNC so moving the cursor never triggers 6 MB PPM disk churn.
        const bool typing = now_ms() - last_input_ms_.load() < 900 || now_ms() - stack_changed_ms_.load() < 900;
        // (Tried: VNC only, with QEMU's refresh forced back to 30 ms after each input. Measured
        // slower than screendumps here: median 106 vs 68 ms key -> pixel in Safari.)
        // WSM's QEMU now refreshes VNC at 16 ms and backs off to 100 ms at most (ui/vnc.c):
        // measured 54 frames a second, 18 ms apart, during a Safari animation, where screendumps
        // gave ~23 (43 ms each, a 6 MB file per frame). VNC is used throughout, screendumps only
        // without it; WSM_STREAM_SCREENDUMPS=1 brings back the screendumps after input.
        static const bool dumps_after_input = [] {
            char v[4]{};
            return GetEnvironmentVariableA("WSM_STREAM_SCREENDUMPS", v, sizeof(v)) > 0 && v[0] == '1';
        }();
        const bool vnc = vnc_live_.load() && !(typing && dumps_after_input);
        int bpp = 4;                                  // VNC: B,G,R,X   screendump: R,G,B

        // Canvas display (docs/canvas-display.md): windows wholly on it come from head 1's frame, all cropped in one
        // lock of its frame source, before head 0's frame is locked. Off (the default) or not ready: routed() is false
        // for every window and this does nothing.
        std::set<uint32_t> from_canvas;
        std::vector<CanvasController::CropReq> canvas_reqs;
        std::map<uint32_t, int> canvas_layer;
        if (canvas_ && !desktop_active_.load()) {
            const bool force = now_ms() - canvas_full > 2000;
            for (const GuestWin& g : list) {
                if (g.wid == kMenuBarWid || !canvas_->routed(g.wid, {g.x, g.y, g.w, g.h})) continue;
                from_canvas.insert(g.wid);
                if (now_ms() - g.changed_ms < 60) continue;           // its bounds trail its pixels while it moves
                CanvasController::CropReq q;
                q.wid = g.wid;
                q.r = {g.x, g.y, g.w, g.h};
                q.force = force || !prev.count(g.wid);
                canvas_layer[g.wid] = g.layer;
                canvas_reqs.push_back(std::move(q));
            }
            if (force && !canvas_reqs.empty()) canvas_full = now_ms();
            if (!canvas_reqs.empty() && !canvas_->crop(canvas_reqs)) canvas_reqs.clear();
        }

        // The frame to crop from: QEMU's VNC framebuffer (only what changed), or a screendump.
        std::unique_lock<std::mutex> fb_lock(fb_mu_, std::defer_lock);
        const uint8_t* src = nullptr;
        int fw = 0, fh = 0;
        int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;     // changed area this round
        if (vnc) {
            fb_lock.lock();
            src = fb_.data(); fw = fb_w_; fh = fb_h_;
            dx0 = dirty_x0_; dy0 = dirty_y0_; dx1 = dirty_x1_; dy1 = dirty_y1_;
            dirty_x0_ = dirty_y0_ = INT_MAX; dirty_x1_ = dirty_y1_ = 0;
            if (fw <= 0 || fh <= 0) { fb_lock.unlock(); Sleep(50); continue; }
            if (!desktop_active_.load() && now_ms() - last_full > 2000) { dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh; last_full = now_ms(); }
        } else {
            // The newest screendump from dump_loop (it already captures the next one meanwhile).
            dump_wanted_ms_.store(now_ms());
            dump_cv_.notify_one();
            {
                std::unique_lock<std::mutex> lk(dump_mu_);
                if (!dump_cv_.wait_for(lk, std::chrono::milliseconds(300), [&] { return dump_seq_ != shot_seq || !running_.load(); }))
                    continue;
                if (!running_.load()) break;
                shot.swap(dump_px_);          // dump_loop refills its own buffer next
                fw = dump_w_; fh = dump_h_;
                shot_seq = dump_seq_;
                dump_taken_ = dump_seq_;
            }
            dump_cv_.notify_all();            // dump_loop may capture the next one now
            if (fw <= 0 || fh <= 0 || shot.size() < static_cast<size_t>(fw) * fh * 3) continue;
            src = shot.data();
            bpp = 3;
            dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh;
        }

        if (desktop_active_.load()) {
            // Mac Desktop mode: the whole screen goes to one Windows window; no cropping, no masking.
            present_desktop(src, fw, fh, bpp, dx0, dy0, dx1, dy1);
            if (fb_lock.owns_lock()) fb_lock.unlock();
            if (vnc) {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return cap_kick_.exchange(false); });
            } else {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return cap_kick_.exchange(false); });
            }
            continue;
        }
        int sw, sh, reported_mh = 0, mb_x0 = 0, mb_x1 = 0, mb_h = 0;
        { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; reported_mh = reported_menubar_h_; mb_x0 = menubar_x0_; mb_x1 = menubar_x1_; mb_h = menubar_h_; }
        double sx = static_cast<double>(fw) / sw, sy = static_cast<double>(fh) / sh;
        compositor_.set_frame_density(static_cast<float>(sx));
        if (dy0 < static_cast<int>(48 * sy) && fw > 200 && fh > 100) {
            // The runtime's menu bar: prefer the exact height from NSScreen.visibleFrame so
            // dark desktop backdrops below the bar never inflate the scan past the real bar.
            auto pix = [&](int x, int y) { return src + (static_cast<size_t>(y) * fw + x) * bpp; };
            const uint8_t* bg = pix(fw / 2, 1);
            auto same = [&](const uint8_t* q) { return std::abs(q[0] - bg[0]) < 12 && std::abs(q[1] - bg[1]) < 12 && std::abs(q[2] - bg[2]) < 12; };
            int bar_h = reported_mh > 0 ? std::min(fh, static_cast<int>(std::lround(reported_mh * sy))) : 0;
            if (bar_h == 0) {
                while (bar_h < std::min(fh, static_cast<int>(32 * sy)) && same(pix(fw / 2, bar_h))) ++bar_h;
            }
            if (bar_h >= static_cast<int>(18 * sy)) {
                std::vector<std::pair<int, int>> runs;
                int start = -1;
                for (int x = 0; x < fw * 3 / 4; ++x) {
                    bool ink = false;
                    for (int y = bar_h / 6; y < bar_h * 5 / 6 && !ink; ++y) {
                        const uint8_t* q = pix(x, y);
                        ink = std::abs(q[0] - bg[0]) > 40 || std::abs(q[1] - bg[1]) > 40 || std::abs(q[2] - bg[2]) > 40;
                    }
                    if (ink && start < 0) start = x;
                    if (!ink && start >= 0) { runs.push_back({start, x - 1}); start = -1; }
                }
                if (runs.size() >= 2 && runs[0].first < static_cast<int>(60 * sx)) {
                    const int x0 = runs[0].second + static_cast<int>(4 * sx);       // after the Apple logo, before the app pill
                    int x1 = runs[1].second;
                    for (size_t i = 2; i < runs.size() && runs[i].first - x1 < static_cast<int>(120 * sx); ++i) x1 = runs[i].second;
                    x1 += static_cast<int>(18 * sx);
                    std::lock_guard<std::mutex> lk(mu_);
                    menubar_x0_ = static_cast<int>(x0 / sx);
                    menubar_x1_ = static_cast<int>(x1 / sx);
                    menubar_h_ = reported_mh > 0 ? reported_mh : static_cast<int>(bar_h / sy);
                    mb_x0 = menubar_x0_; mb_x1 = menubar_x1_; mb_h = menubar_h_;
                }
            }
        }

        struct Out { uint32_t wid; int pw, ph, y0, y1; bool full; std::vector<uint8_t> px; double radius = 24; int bar_h_px = 0; double scale = 1.0; uint8_t skirt_bg[4]{0, 0, 0, 255}; };
        std::vector<Out> outs;
        for (CanvasController::CropReq& q : canvas_reqs) {
            if (!q.got) continue;                                    // nothing changed in it
            Out o{q.wid, q.pw, q.ph, 0, q.ph - 1, true, std::move(q.px)};
            o.radius = full.count(q.wid) ? 0.0 : corner_radius(canvas_layer[q.wid], false) * q.density;
            if (winshot_) ws_note[q.wid] = "canvas display";
            outs.push_back(std::move(o));
        }
        for (const GuestWin& g : list) {
            if (from_canvas.count(g.wid)) {                          // cropped from the canvas display above
                if ((g.menubar_child || g.layer == 101) && !g.trim_known) {
                    // A menu there has no trim to wait for: it shows as it is.
                    std::lock_guard<std::mutex> lk(mu_);
                    if (auto wi = wins_.find(g.wid); wi != wins_.end()) { wi->second.trim_known = true; sync_host_window(wi->second); }
                }
                continue;
            }
            // Per-window capture (WSM_WINSHOT=1): the guest helper delivers this window's own pixels,
            // so nothing from windows on top of it can appear and no masking is needed. Windows it
            // does not serve (helper down, permission denied, no frame yet) use the crop path below.
            if (winshot_) {
                const std::string why = winshot_->why_not(g.wid);
                const bool on = why.empty();
                auto pit = ws_on.find(g.wid);
                if (pit == ws_on.end() || pit->second != on) {
                    ws_log("winshot: window " + std::to_string(g.wid) + " (" + g.owner + " " + std::to_string(g.w) + "x" +
                           std::to_string(g.h) + ") -> " + (on ? "winshot frames" : "crop-and-mask path: " + why));
                    ws_on[g.wid] = on;
                }
                ws_note[g.wid] = on ? "winshot" : why;
            }
            if (winshot_ && winshot_->serving(g.wid)) {
                WinshotClient::Frame wf;
                if (!winshot_->take(g.wid, wf)) { ws_note[g.wid] = "winshot, no new frame"; continue; }   // unchanged: the last frame stays up
                if (stats_on()) {
                    const double now_d = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
                    stats_frame(g.wid, [&](resize::WindowStats& s) {
                        s.bytes += wf.raw_bytes; s.wire_bytes += wf.wire_bytes;
                        s.transfer.add(wf.transfer_ms);
                        s.queue.add(now_d - wf.arrived_ms);
                        if (wf.capture_ms >= 0) s.capture.add(wf.capture_ms);
                        if (wf.encode_ms >= 0) s.encode.add(wf.encode_ms);
                    });
                }
                ++ws_taken[g.wid];
                ws_note[g.wid] = "winshot, frame taken";
                Out o{g.wid, wf.w, wf.h, 0, wf.h - 1, true, std::move(wf.bgra)};
                o.radius = full.count(g.wid) ? 0.0 : corner_radius(g.layer, g.menubar_child) * std::min(sx, sy);
                for (size_t i = 3; i < o.px.size(); i += 4) o.px[i] = 255;
                outs.push_back(std::move(o));
                continue;
            }
            int px = static_cast<int>(g.x * sx), py = static_cast<int>(g.y * sy);
            int pw = static_cast<int>(g.w * sx), ph = static_cast<int>(g.h * sy);
            const bool is_menubar = g.wid == kMenuBarWid;
            if (px < 0) { pw += px; px = 0; }
            if (py < 0) { ph += py; py = 0; }
            if (!is_menubar && px + pw > fw) pw = fw - px;
            if (!is_menubar && py + ph > fh) ph = fh - py;
            if (pw <= 0 || ph <= 0) continue;
            // While a window is moving inside the runtime, its reported bounds trail the pixels;
            // presenting then would show the wrong area (flicker). Wait until it settles.
            if (now_ms() - g.changed_ms < 60) continue;
            // An app moving or resizing its own window (a player fitting a new video, a window
            // animating open or to a new size) reports its bounds after the pixels have already
            // moved, frame by frame, so each crop in between held a strip of the macOS desktop
            // at one edge. Keep the last whole frame until the bounds have stopped changing.
            // A resize the user drags on Windows stays live: there the pixels follow the edge.
            const bool user_resizing = resizing == (kIdBase | g.wid);
            if (app_layer(g.layer) && !user_resizing && prev.count(g.wid) && now_ms() - g.changed_ms < 250) continue;
            auto geom = std::make_tuple(px, py, pw, ph);
            bool geom_changed = prev_geom[g.wid] != geom;
            // Nothing changed inside this window: no work at all.
            const bool must_redo = settled && redo.count(g.wid);
            if (!must_redo && !geom_changed && prev.count(g.wid) && !(dx0 < px + pw && px < dx1 && dy0 < py + ph && py < dy1)) continue;
            if (settled) redo.erase(g.wid); else redo.insert(g.wid);
            // Parts covered by other windows inside the runtime (crop-relative pixel rects).
            // Those pixels belong to the other app; they're masked below.
            struct Rc { int x0, y0, x1, y1; };
            std::vector<Rc> cover;
            std::vector<Rc> own;   // the app's own pop-ups, menus and sheets above it (shown as they are)
            for (const GuestWin& w2 : list) {
                if (w2.wid == g.wid || w2.z <= g.z || w2.wid == kMenuBarWid) continue;   // WSM's bar: not in the runtime
                // The app's own dropdowns, popovers, sheets and menus: nothing foreign to hide
                // (their own Windows window covers that spot), and masking them froze the parent
                // around them, e.g. Safari's address bar above its Favorites dropdown.
                // Except menus opened from WSM's menu bar: on Windows they hang from the bar, so
                // their pixels inside the app's window would show as a second copy of the menu.
                if (w2.pid == g.pid && !w2.menubar_child) {
                    int ox0 = static_cast<int>(w2.x * sx) - px, oy0 = static_cast<int>(w2.y * sy) - py;
                    int ox1 = static_cast<int>((w2.x + w2.w) * sx) - px, oy1 = static_cast<int>((w2.y + w2.h) * sy) - py;
                    ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                    if (ox0 < ox1 && oy0 < oy1) own.push_back({ox0, oy0, ox1, oy1});
                    continue;
                }
                // Plus its shadow, which macOS draws outside the window's bounds (deeper below).
                // Use raw guest bounds for menu windows so no part of a menu can leak through into
                // the app window underneath it.
                const int w2x = w2.raw_w > 0 ? w2.raw_x : w2.x;
                const int w2y = w2.raw_h > 0 ? w2.raw_y : w2.y;
                const int w2w = w2.raw_w > 0 ? w2.raw_w : w2.w;
                const int w2h = w2.raw_h > 0 ? w2.raw_h : w2.h;
                const int sh_side = app_layer(w2.layer) ? 28 : 12, sh_below = app_layer(w2.layer) ? 44 : 16;
                int ox0 = static_cast<int>((w2x - sh_side) * sx) - px, oy0 = static_cast<int>((w2y - sh_side) * sy) - py;
                int ox1 = static_cast<int>((w2x + w2w + sh_side) * sx) - px, oy1 = static_cast<int>((w2y + w2h + sh_below) * sy) - py;
                ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                if (ox0 < ox1 && oy0 < oy1) cover.push_back({ox0, oy0, ox1, oy1});
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end()) wi->second.covered_rects = static_cast<int>(cover.size());
            }
            Out o{g.wid, pw, ph, 0, ph - 1, true, {}};
            o.scale = std::min(sx, sy);
            o.radius = full.count(g.wid) ? 0.0 : corner_radius(g.layer, g.menubar_child) * o.scale;
            o.px.resize(static_cast<size_t>(pw) * ph * 4);
            const size_t stride = static_cast<size_t>(pw) * 4;
            if (is_menubar) {
                // Pad menu items right of the rounded top-left corner and extend the bar's
                // background across the full app window width without pulling in status icons.
                const int bar_rows = std::clamp(mb_h > 0 ? static_cast<int>(std::lround(mb_h * sy)) : ph, 1, std::min(ph, fh - py));
                const int pad_l = std::min(pw, static_cast<int>(std::lround(kMenuBarPadL * sx)));
                const int items_w = std::clamp(static_cast<int>((mb_x1 - mb_x0) * sx), 0, std::min(pw - pad_l, fw - px));
                // Sample empty bar colour from screen centre so hovering the last menu item
                // ("Help") never streaks its highlight pill across the rest of the bar.
                const int bg_x = std::clamp(fw / 2, 0, fw - 1);
                for (int row = 0; row < bar_rows; ++row) {
                    const uint8_t* r = src + (static_cast<size_t>(py + row) * fw + px) * bpp;
                    uint8_t* d = &o.px[row * stride];
                    if (bpp == 4) {
                        const uint8_t* bgp = src + (static_cast<size_t>(py + row) * fw + bg_x) * 4;
                        for (int c = 0; c < pad_l; ++c) {
                            uint8_t* outp = d + static_cast<size_t>(c) * 4;
                            outp[0] = bgp[0]; outp[1] = bgp[1]; outp[2] = bgp[2]; outp[3] = 255;
                        }
                        if (items_w > 0) std::memcpy(d + static_cast<size_t>(pad_l) * 4, r, static_cast<size_t>(items_w) * 4);
                        for (int c = pad_l + items_w; c < pw; ++c) {
                            uint8_t* outp = d + static_cast<size_t>(c) * 4;
                            outp[0] = bgp[0]; outp[1] = bgp[1]; outp[2] = bgp[2]; outp[3] = 255;
                        }
                    } else {
                        const uint8_t* bgp = src + (static_cast<size_t>(py + row) * fw + bg_x) * 3;
                        for (int c = 0; c < pad_l; ++c, d += 4) { d[0] = bgp[2]; d[1] = bgp[1]; d[2] = bgp[0]; d[3] = 255; }
                        for (int c = 0; c < items_w; ++c, r += 3, d += 4) { d[0] = r[2]; d[1] = r[1]; d[2] = r[0]; d[3] = 255; }
                        for (int c = pad_l + items_w; c < pw; ++c, d += 4) { d[0] = bgp[2]; d[1] = bgp[1]; d[2] = bgp[0]; d[3] = 255; }
                    }
                }
                if (ph > bar_rows) {
                    o.bar_h_px = bar_rows;
                    const uint8_t* last_bg = &o.px[static_cast<size_t>(bar_rows - 1) * stride + static_cast<size_t>(pw - 1) * 4];
                    o.skirt_bg[0] = last_bg[0]; o.skirt_bg[1] = last_bg[1]; o.skirt_bg[2] = last_bg[2]; o.skirt_bg[3] = 255;
                }
            } else {
                for (int row = 0; row < ph; ++row) {
                    const uint8_t* r = src + (static_cast<size_t>(py + row) * fw + px) * bpp;
                    if (bpp == 4) { std::memcpy(&o.px[row * stride], r, stride); continue; }
                    uint8_t* d = &o.px[row * stride];
                    for (int c = 0; c < pw; ++c, r += 3, d += 4) { d[0] = r[2]; d[1] = r[1]; d[2] = r[0]; d[3] = 255; }
                }
            }
            // A menu from WSM's bar: find its panel inside its window once (see trim_l). The panel
            // is the one colour that fills most of the middle; columns and rows where that colour
            // is common are the panel's. Outside it lay whatever was behind (Terminal's text).
            if ((g.menubar_child || g.layer == 101) && !g.trim_known && pw > 40 && ph > 40) {
                std::map<uint32_t, int> hist;
                for (int row = ph * 3 / 10; row < ph * 7 / 10; row += 2)
                    for (int c = pw * 3 / 10; c < pw * 7 / 10; c += 2) {
                        const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                        hist[q[0] | (q[1] << 8) | (q[2] << 16)]++;
                    }
                uint32_t bg = 0; int best = 0;
                for (auto& [k, n] : hist) if (n > best) { best = n; bg = k; }
                // If macOS is still mid-switch and hasn't painted the menu yet (pure dark backdrop),
                // retry on the next frame instead of locking in bogus trim margins.
                const bool dark_bg = (bg & 255) < 28 && ((bg >> 8) & 255) < 28 && ((bg >> 16) & 255) < 28;
                if (dark_bg && now_ms() - g.changed_ms < 200) continue;
                auto panel_px = [&](int c, int row) {
                    const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                    return std::abs(q[0] - static_cast<int>(bg & 255)) <= 8 && std::abs(q[1] - static_cast<int>((bg >> 8) & 255)) <= 8 &&
                           std::abs(q[2] - static_cast<int>((bg >> 16) & 255)) <= 8;
                };
                std::vector<int> col(pw, 0), rowc(ph, 0);
                for (int row = 0; row < ph; ++row)
                    for (int c = 0; c < pw; ++c)
                        if (panel_px(c, row)) { col[c]++; rowc[row]++; }
                const int cmax = *std::max_element(col.begin(), col.end()), rmax = *std::max_element(rowc.begin(), rowc.end());
                int l = 0, r = pw - 1, t = 0, b = ph - 1;
                // Walk inward only through transparent shadow (< 15% panel background), so short
                // submenus with dense text (e.g. 2-item Services menus) are never cropped mid-label.
                while (l < r && col[l] * 100 < cmax * 15) ++l;
                while (r > l && col[r] * 100 < cmax * 15) --r;
                while (t < b && rowc[t] * 100 < rmax * 15) ++t;
                while (b > t && rowc[b] * 100 < rmax * 15) --b;
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end() && wi->second.raw_w == g.raw_w && wi->second.raw_h == g.raw_h) {
                    GuestWin& m = wi->second;
                    m.trim_known = true;
                    // Only a clear frame of see-through margin is cut (a menu over a page of
                    // its own colour shows as it was).
                    const int cx = static_cast<int>(-std::min(m.raw_x, 0) * sx);   // cols cut off left of the screen
                    const int cy = static_cast<int>(-std::min(m.raw_y, 0) * sy);   // rows cut off above the screen
                    int tl = static_cast<int>((l + cx) / sx), tr = static_cast<int>((pw - 1 - r) / sx);
                    int tt = static_cast<int>((t + cy) / sy), tb = static_cast<int>((ph - 1 - b) / sy);
                    // macOS 27 wraps menus in a ~75 pt transparent shadow border on all four sides
                    // (symmetric horizontally and vertically), whereas macOS 26 reports exact panel
                    // bounds. Only trim when all four sides show a clear symmetric shadow border so
                    // translucent Liquid Glass menus straddling dark desktop and light app windows
                    // are never cropped.
                    const bool has_shadow_frame = tl > 10 && tr > 10 && tt > 10 && tb > 10 &&
                                                  std::abs(tl - tr) <= 25 && std::abs(tt - tb) <= 35;
                    int trim_l = has_shadow_frame ? tl + 1 : 0;
                    int trim_r = has_shadow_frame ? tr + 1 : 0;
                    int trim_t = has_shadow_frame ? tt + 1 : 0;
                    int trim_b = has_shadow_frame ? tb + 1 : 0;
                    if (m.raw_w - trim_l - trim_r < 60 || m.raw_h - trim_t - trim_b < 24) {
                        trim_l = trim_r = trim_t = trim_b = 0;
                    }
                    if (trim_l > 0 || trim_r > 0 || trim_t > 0 || trim_b > 0) {
                        m.trim_l = trim_l; m.trim_r = trim_r; m.trim_t = trim_t; m.trim_b = trim_b;
                        m.x = m.raw_x + trim_l; m.y = m.raw_y + trim_t;
                        m.w = m.raw_w - trim_l - trim_r; m.h = m.raw_h - trim_t - trim_b;
                    }
                    m.changed_ms = 0;
                    sync_host_window(m);
                }
                continue;   // next round crops the panel alone
            }
            auto pit = clean.find(g.wid);
            const bool have_prev = pit != clean.end() && pit->second.size() == o.px.size();
            uint8_t fill[4] = {236, 236, 236, 255};
            if (!cover.empty() || (!own.empty() && !have_prev)) {
                // Keep this window's own last pixels there; never seen yet: its own background
                // (most common colour of a row through its uncovered content).
                if (!have_prev) {
                    std::map<uint32_t, int> hist;
                    for (int row = std::min(ph - 1, 60); row < ph; row += std::max(1, ph / 16))
                        for (int c = 0; c < pw; c += 3) {
                            bool hid = false;
                            for (auto& rc : cover) hid |= c >= rc.x0 && c < rc.x1 && row >= rc.y0 && row < rc.y1;
                            if (hid) continue;
                            const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                            hist[q[0] | (q[1] << 8) | (q[2] << 16)]++;
                        }
                    int best = 0;
                    for (auto& [k, n] : hist)
                        if (n > best) { best = n; fill[0] = k & 255; fill[1] = (k >> 8) & 255; fill[2] = (k >> 16) & 255; }
                }
            }
            if (!cover.empty()) {
                for (auto& rc : cover)
                    for (int row = rc.y0; row < rc.y1; ++row) {
                        uint8_t* d = &o.px[(static_cast<size_t>(row) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(row) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
            }
            if (settled) {
                // The stack is settled: these pixels are its own, except where its own pop-ups,
                // menus and sheets sit. Those are kept as they were before, so a covered part
                // never shows one again after it closed: Safari's address suggestions came back
                // inside Safari wherever another app covered it (#248).
                std::vector<uint8_t> keep = o.px;
                for (auto& rc : own)
                    for (int row = rc.y0; row < rc.y1; ++row) {
                        uint8_t* d = &keep[(static_cast<size_t>(row) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(row) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
                // Promote the frame saved earlier if a list read after it (two reads on: the one
                // running then may have begun before it) still shows this stack, then save this one.
                const uint64_t seq = list_seq_.load();
                auto pc = pending_clean.find(g.wid);
                if (pc != pending_clean.end() && pc->second.px.size() == keep.size() &&
                    seq >= pc->second.seq + 2 && stack_changed_ms_.load() < pc->second.at)
                    clean[g.wid] = std::move(pc->second.px);
                if (pc == pending_clean.end() || pc->second.px.empty() || pc->second.px.size() != keep.size() ||
                    stack_changed_ms_.load() >= pc->second.at)
                    pending_clean[g.wid] = Pending{std::move(keep), seq, now_ms()};
            } else {
                pending_clean.erase(g.wid);   // taken while the stack moved: may hold another app
                if (auto ci = clean.find(g.wid); ci != clean.end() && ci->second.size() != o.px.size()) clean.erase(ci);
            }
            prev_geom[g.wid] = geom;
            outs.push_back(std::move(o));
        }
        if (fb_lock.owns_lock()) fb_lock.unlock();  // the VNC thread may write again
        if (winshot_ && now_ms() - ws_last_log >= 5000) {
            ws_last_log = now_ms();
            std::string line = "winshot: " + winshot_->status() + " | windows:";
            for (const GuestWin& g : list) {
                auto n = ws_note.find(g.wid);
                line += " [" + std::to_string(g.wid) + " " + g.owner + ": " + (n == ws_note.end() ? "?" : n->second) +
                        ", presented=" + std::to_string(ws_taken[g.wid]) + "]";
            }
            if (line != ws_last_line) { ws_last_line = line; ws_log(line); }   // only when something changed
        }

        const bool measure = stats_on();
        auto clock_ms = [] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
        for (Out& o : outs) {
            const double t_prep = measure ? clock_ms() : 0;
            const size_t stride = static_cast<size_t>(o.pw) * 4;
            if (o.wid == kMenuBarWid && o.bar_h_px > 0) {
                // Top bar: round only the top-left and top-right corners; leave the bottom flat
                // and extend two concave corner cusps downward that hug the app window's rounded
                // top corners while staying transparent (click-through) over the window itself.
                for (size_t i = 3; i < static_cast<size_t>(o.bar_h_px) * stride; i += 4) o.px[i] = 255;
                std::memset(o.px.data() + static_cast<size_t>(o.bar_h_px) * stride, 0,
                            static_cast<size_t>(o.ph - o.bar_h_px) * stride);
                auto eval_cubic = [](double a, double b, double c, double d, double t) {
                    const double u = 1.0 - t;
                    return u * u * u * a + 3.0 * u * u * t * b + 3.0 * u * t * t * c + t * t * t * d;
                };
                auto cont_x = [&](double y_norm) {
                    if (y_norm <= 0.0) return 1.52866483;
                    if (y_norm >= 1.52866483) return 0.0;
                    struct Seg { double x0, y0, x1, y1, x2, y2, x3, y3; };
                    static constexpr Seg kSegs[3] = {
                        {1.52866483, 0.0, 1.08849323, 0.0, 0.86840689, 0.0, 0.63149399, 0.07491100},
                        {0.63149399, 0.07491100, 0.37282392, 0.16906013, 0.16906013, 0.37282392, 0.07491100, 0.63149399},
                        {0.07491100, 0.63149399, 0.0, 0.86840689, 0.0, 1.08849323, 0.0, 1.52866483},
                    };
                    for (const auto& s : kSegs) {
                        if (y_norm >= s.y0 && y_norm <= s.y3) {
                            double lo = 0.0, hi = 1.0;
                            for (int k = 0; k < 16; ++k) {
                                const double mid = 0.5 * (lo + hi);
                                if (eval_cubic(s.y0, s.y1, s.y2, s.y3, mid) < y_norm) lo = mid; else hi = mid;
                            }
                            return eval_cubic(s.x0, s.x1, s.x2, s.x3, 0.5 * (lo + hi));
                        }
                    }
                    return 0.0;
                };
                // 1. Round top-left and top-right corners of the menu bar itself.
                const double r_top = std::min(18.0 * o.scale, std::min(o.bar_h_px, o.pw / 2) / 1.52866483);
                const int top_ext = std::min(static_cast<int>(std::ceil(r_top * 1.52866483)), std::min(o.bar_h_px, o.pw / 2));
                if (r_top >= 1.0 && top_ext > 0) {
                    std::vector<double> tb(static_cast<size_t>(top_ext) * 4);
                    for (int i = 0; i < top_ext * 4; ++i) tb[static_cast<size_t>(i)] = r_top * cont_x(((i + 0.5) / 4.0) / r_top);
                    for (int y = 0; y < top_ext; ++y) {
                        for (int x = 0; x < top_ext; ++x) {
                            double cov = 1.0;
                            if (y <= x) {
                                const double b0 = tb[static_cast<size_t>(x) * 4];
                                if (y >= b0) break;
                                cov = 0.25 * (std::clamp(y + 1.0 - b0, 0.0, 1.0) + std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 1], 0.0, 1.0) +
                                              std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 2], 0.0, 1.0) + std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 3], 0.0, 1.0));
                            } else {
                                const double b0 = tb[static_cast<size_t>(y) * 4];
                                if (x >= b0) continue;
                                cov = 0.25 * (std::clamp(x + 1.0 - b0, 0.0, 1.0) + std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 1], 0.0, 1.0) +
                                              std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 2], 0.0, 1.0) + std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 3], 0.0, 1.0));
                            }
                            if (cov >= 1.0) continue;
                            for (int xx : {x, o.pw - 1 - x}) {
                                auto* p = &o.px[(static_cast<size_t>(y) * o.pw + xx) * 4];
                                for (int c = 0; c < 4; ++c) p[c] = static_cast<uint8_t>(p[c] * cov + 0.5);
                            }
                        }
                    }
                }
                // 2. Concave skirt hugging the app window's 28 pt continuous rounded top corners.
                const int skirt_h = o.ph - o.bar_h_px;
                const double r_win = std::min(28.0 * o.scale, std::min(skirt_h, o.pw / 2) / 1.52866483);
                const int win_ext = std::min(static_cast<int>(std::ceil(r_win * 1.52866483)), std::min(skirt_h, o.pw / 2));
                if (r_win >= 1.0 && win_ext > 0) {
                    std::vector<double> wb(static_cast<size_t>(win_ext) * 4);
                    for (int i = 0; i < win_ext * 4; ++i) wb[static_cast<size_t>(i)] = r_win * cont_x(((i + 0.5) / 4.0) / r_win);
                    for (int sy_i = 0; sy_i < win_ext; ++sy_i) {
                        for (int x = 0; x < win_ext; ++x) {
                            double wcov = 1.0;
                            if (sy_i <= x) {
                                const double b0 = wb[static_cast<size_t>(x) * 4];
                                if (sy_i >= b0) break;
                                wcov = 0.25 * (std::clamp(sy_i + 1.0 - b0, 0.0, 1.0) + std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 1], 0.0, 1.0) +
                                               std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 2], 0.0, 1.0) + std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 3], 0.0, 1.0));
                            } else {
                                const double b0 = wb[static_cast<size_t>(sy_i) * 4];
                                if (x >= b0) continue;
                                wcov = 0.25 * (std::clamp(x + 1.0 - b0, 0.0, 1.0) + std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 1], 0.0, 1.0) +
                                               std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 2], 0.0, 1.0) + std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 3], 0.0, 1.0));
                            }
                            if (wcov >= 1.0) continue;
                            const double a = std::clamp((1.0 - wcov) * 1.15, 0.0, 1.0);
                            const int yy = o.bar_h_px + sy_i;
                            for (int xx : {x, o.pw - 1 - x}) {
                                auto* p = &o.px[(static_cast<size_t>(yy) * o.pw + xx) * 4];
                                for (int c = 0; c < 4; ++c) p[c] = static_cast<uint8_t>(o.skirt_bg[c] * a + 0.5);
                            }
                        }
                    }
                }
            } else {
                if (bpp == 4) for (size_t i = 3; i < o.px.size(); i += 4) o.px[i] = 255;
                round_window_pixels(o.px.data(), o.pw, o.ph, o.radius);
            }
            // Only upload the rows that changed since the last frame of this window.
            auto& last = prev[o.wid];
            o.full = last.size() != o.px.size();
            if (!o.full) {
                while (o.y0 < o.ph && std::memcmp(&last[o.y0 * stride], &o.px[o.y0 * stride], stride) == 0) ++o.y0;
                if (o.y0 == o.ph) continue;  // unchanged
                while (o.y1 > o.y0 && std::memcmp(&last[o.y1 * stride], &o.px[o.y1 * stride], stride) == 0) --o.y1;
            }
            const double t_present = measure ? clock_ms() : 0;
            bool ok = o.full ? compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data())
                             : compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data(),
                                                              0, o.y0, o.pw, o.y1 - o.y0 + 1);
            if (!ok) continue;
            if (measure) {
                const double t_end = clock_ms();
                stats_frame(o.wid, [&](resize::WindowStats& s) {
                    ++s.frames;
                    s.prepare.add(t_present - t_prep);
                    s.present.add(t_end - t_present);
                });
                stats_shown(o.wid, static_cast<int>(std::lround(o.pw / sx)), static_cast<int>(std::lround(o.ph / sy)));
            }
            frames_.fetch_add(1);
            if (diag_wait_.exchange(false)) diag_lat_ms_.store(now_ms() - last_input_ms_.load());
            // A new frame size (first frame, resize): the traffic lights' AX rects move with it.
            if (o.full) chrome_mark(o.wid, 150);
            if (resizing != (kIdBase | o.wid)) {
                // (Not while the user drags this window's edge: one full copy less per frame; the first
                // frame after the drag, or the catch-up below, brings it up to date.)
                std::lock_guard<std::mutex> lk(frame_mu_);
                Frame& fr = frames_by_win_[o.wid];
                fr.w = o.pw; fr.h = o.ph; fr.px = o.px;
            }
            prev_dims[o.wid] = {o.pw, o.ph};
            last = std::move(o.px);
        }
        if (!resizing) {
            // A drag ended with no new frame since: the hit-test copy takes the last presented pixels.
            std::lock_guard<std::mutex> lk(frame_mu_);
            for (auto& [wid, px] : prev) {
                Frame& fr = frames_by_win_[wid];
                auto d = prev_dims.find(wid);
                if (d == prev_dims.end() || px.empty()) continue;
                if (fr.w != d->second.first || fr.h != d->second.second) {
                    const auto [w, h] = d->second;
                    if (w > 0 && h > 0 && static_cast<size_t>(w) * h * 4 == px.size()) { fr.w = w; fr.h = h; fr.px = px; }
                }
            }
        }
        stats_tick();

        if (vnc) {
            // Event driven: wake when QEMU sends changed pixels or the window list changes.
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return cap_kick_.exchange(false); });
        } else {
            // Screendumps: as fast as they come while the user types or clicks; ~6 fps otherwise
            // (only when VNC isn't available).
            int64_t budget = typing ? 0 : 160;   // typing: dump_loop paces it
            int64_t spent = now_ms() - t0;
            if (typing) diag_cycle_ms_.store(spent);
            if (spent < budget) {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(budget - spent), [&] { return cap_kick_.exchange(false); });
            }
        }
    }
}

bool WindowStreamer::on_text(uint64_t window_id, const std::string& utf8) {
    last_user_ms_.store(now_ms());   // real keyboard/mouse input from the PC (host governor and idle pause)
    if ((window_id & kIdBase) == 0) return false;
    forward_text(utf8);
    return true;
}

void WindowStreamer::forward_text(const std::string& utf8) {
    if (utf8.empty()) return;
    const text::Plan plan = text::plan_text(utf8);
    if (plan.all_keys) {                                    // plain US characters: normal key events
        for (const std::string& e : plan.events) queue_events(e);
        return;
    }
    // The whole run goes to the helper so the characters stay in order (key events and the helper's
    // injection travel on different paths).
    if (winshot_ && winshot_->send_text(utf8)) {
        last_input_ms_.store(now_ms());
        last_activity_ms_.store(now_ms());
        return;
    }
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
        wsm::core::LogTo(root_, "window-stream.log")
            << "text input: non-US characters need the wsm_winshot helper (WSM_WINSHOT=1, Accessibility granted); typing only the US-keyboard characters\n";
    for (char32_t c : text::utf8_to_codepoints(utf8)) {
        text::KeyStroke k;
        if (!text::us_keystroke(c, k)) continue;
        for (const std::string& e : text::stroke_events(k)) queue_events(e);
    }
    return;
}

// ===================================================================================================
// Mac Desktop mode
// ===================================================================================================

bool WindowStreamer::desktop_open(const DesktopOptions& o, std::string& err) {
    desktop::ScaleMode sm;
    desktop::ModifierMode mm;
    if (!desktop::parse_scale(o.scale, sm)) { err = "scale must be fit, fill, integer or native"; return false; }
    if (!desktop::parse_modifier_mode(o.modifiers, mm)) { err = "modifiers must be windows or mac"; return false; }
    desktop::Filter fl = desktop::Filter::Auto;
    if (!desktop::parse_filter(o.filter, fl)) { err = "filter must be auto, nearest, bilinear, bicubic or lanczos"; return false; }
    std::vector<int> span_set; bool span_all = false;
    if (!desktop::parse_monitor_set(o.span, span_set, span_all)) { err = "span must be \"all\" or a list of monitor numbers"; return false; }
    const bool want_span = span_all || !span_set.empty();
    std::lock_guard<std::mutex> lk(desktop_mu_);
    if (desktop_ && desktop_->is_open()) {                     // already open: apply the changed settings
        mod_mode_ = mm;
        desktop_opts_ = o;
        desktop_->set_scale(sm);
        desktop_->set_fullscreen(o.borderless);
        desktop_->set_capture_system_keys(o.capture_keys);
        desktop_->set_filter(fl);
        desktop_->set_sharpen(static_cast<float>(o.sharpen));
        if (want_span) desktop_->set_monitor(-2);
        else if (o.monitor >= 0) desktop_->set_monitor(o.monitor);
        return true;
    }
    if (!running_.load()) { err = "the window streamer is not running"; return false; }
    if (!watching_.load() && !o.full_session) { err = "macOS is not running yet (no desktop to show)"; return false; }
    mod_mode_ = mm;
    desktop_opts_ = o;
    DesktopWindow::Callbacks cb;
    // Extra Mac displays (docs/multi-display.md): while they are routed, every window's pointer goes to its own Mac display.
    cb.on_pointer_move = [this](int ax, int ay) { if (!multi_route(0, ax, ay, false)) queue_events(desktop::abs_event(ax, ay), false); };
    cb.on_button = [this](int b, bool down, int ax, int ay) {
        if (multi_route(0, ax, ay, true)) desk_button_only(b, down);
        else desk_button(b, down, ax, ay);
    };
    cb.on_wheel = [this](float dy, float dx) {
        for (const std::string& e : desk_wheel_.add(dy, dx)) queue_events(e);
    };
    cb.on_key = [this](uint32_t vk, bool down, bool repeat) { desk_key(vk, down, repeat); };
    cb.on_text = [this](const std::string& t) { forward_text(t); };
    cb.on_focus_lost = [this] { release_held_input(true); };
    cb.on_focus_gained = [this] {
        // Caps Lock: bring the guest's state in line with Windows' (a held tap, macOS ignores instant ones).
        const bool want = (GetKeyState(VK_CAPITAL) & 1) != 0;
        if (want != desk_caps_) {
            desk_caps_ = want;
            std::thread([this] {
                queue_events(desktop::key_event("caps_lock", true));
                Sleep(150);
                queue_events(desktop::key_event("caps_lock", false));
            }).detach();
        }
    };
    cb.on_closed = [this] { std::thread([this] { desktop_close(); }).detach(); };   // called on the window thread
    cb.on_log = [this](const std::string& t) { wsm::core::LogTo(root_, "window-stream.log") << "desktop mode: " << t << "\n"; };
    cb.on_open_settings = [] {                                                       // toolbar "Settings": the Manager (Desktop page)
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring dir(self);
        dir.erase(dir.find_last_of(L"\\/") + 1);
        ShellExecuteW(nullptr, L"open", (dir + L"WsmManager.exe").c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    };
    auto win = std::make_unique<DesktopWindow>(cb);
    DesktopWindow::Options wo;
    wo.monitor = o.monitor;
    wo.scale = sm;
    wo.fullscreen = o.borderless;
    wo.capture_system_keys = o.capture_keys;
    wo.guest_cursor = o.guest_cursor;
    wo.filter = fl;
    wo.sharpen = static_cast<float>(o.sharpen);
    wo.span = want_span;
    wo.span_monitors = span_set;
    wo.show_toolbar = o.toolbar;
    wo.exclusive = o.exclusive && o.borderless && !want_span;   // independent flip needs a single borderless-fullscreen output
    if (want_span) wo.fullscreen = true;
    wo.title = L"macOS";
    // Real extra Mac displays: head 0 goes to the plan's main monitor, one window per extra monitor follows once they are plugged.
    sd::Plan multi_plan;
    sd::Settings multi_set;
    bool use_multi = false;
    if (!want_span && o.extra_displays && !o.full_session) {
        // A macOS 27 runtime's GPU device has one display (macos27.hpp): no extra displays there.
        if (!runtime_is_macos27(root_, root_ + "\\runtime\\reims-ctl\\vms\\wsm-default")) multi_set = sd::load_settings(root_);
        if (multi_set.enabled()) {
            const auto mons = gd::windows_monitors();
            const int asked = o.monitor;   // only an explicit request names the monitor of head 0 (else the setting, else the primary monitor)
            int sw, sh;
            { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
            multi_plan = sd::plan_for(multi_set, mons, asked, {sw > 0 ? sw : 1920, sh > 0 ? sh : 1080});
            use_multi = !multi_plan.a.monitors.empty();
            if (use_multi && multi_plan.a.main >= 0) wo.monitor = multi_plan.a.main;
        }
    }
    if (!win->open(wo, err)) return false;

    desk_src_w_ = desk_src_h_ = 0;
    desk_force_full_ = true;
    desktop_ = std::move(win);
    desktop_active_.store(true);
    compositor_.set_parked(true);                              // hide the per-app windows (the apps keep running)
    if (winshot_) winshot_->set_windows({});                   // UNSUB: stop per-window capture while the desktop is shown
    release_held_input(true);
    {
        std::lock_guard<std::mutex> fl(fb_mu_);                // first frame: the whole screen
        dirty_x0_ = 0; dirty_y0_ = 0; dirty_x1_ = fb_w_; dirty_y1_ = fb_h_;
    }
    cap_kick_.store(true);
    cap_cv_.notify_one();
    if (use_multi) {
        MultiDisplay::Deps md;
        md.root = root_;
        md.qmp = [q = cap_qmp_](const std::string& cmd, std::string& resp) { return q->execute(cmd, resp, 2500); };
        md.cap_qmp = cap_qmp_;
        md.ppm_path = ppm_path_;
        md.winshot = winshot_.get();
        md.canvas_plugged = [this] { return canvas_ && canvas_->plugged(); };
        md.queue_events = [this](const std::string& e, bool urgent) { queue_events(e, urgent); };
        md.button = [this](int b, bool down) { desk_button_only(b, down); };
        md.log = [this](const std::string& m) { wsm::core::LogTo(root_, "window-stream.log") << m << "\n"; };
        md.kick = [this] { cap_kick_.store(true); cap_cv_.notify_one(); };
        md.shared = cb;
        auto m = std::make_shared<MultiDisplay>(std::move(md));
        m->start(multi_set, multi_plan, wo);
        std::lock_guard<std::mutex> mk(multi_mu_);
        multi_ = std::move(m);
    }
    wsm::core::LogTo(root_, "window-stream.log")
        << "desktop mode: opened (monitor " << o.monitor << ", " << o.scale << (o.borderless ? ", fullscreen" : ", windowed") << ")\n";
    if (!o.full_session) std::thread([this, mr = o.match_resolution] { desktop_prepare_guest(true, mr); }).detach();
    return true;
}

void WindowStreamer::desktop_close() {
    {
        // The extra displays first: their windows close and their heads are unplugged while Desktop mode still counts as active, so the
        // canvas (head 1) does not plug again in the middle of it (both write the device's `connected` mask).
        std::shared_ptr<MultiDisplay> m;
        { std::lock_guard<std::mutex> mk(multi_mu_); m = std::move(multi_); }
        if (m) m->stop();
    }
    std::unique_ptr<DesktopWindow> win;
    {
        std::lock_guard<std::mutex> lk(desktop_mu_);
        const bool was_active = desktop_active_.exchange(false);
        if (!was_active && !desktop_) return;
        win = std::move(desktop_);
    }
    if (win) win->close();
    win.reset();
    compositor_.set_parked(false);                             // the app windows come back where they were
    release_held_input(true);
    cap_kick_.store(true);
    cap_cv_.notify_one();
    wsm::core::LogTo(root_, "window-stream.log") << "desktop mode: closed\n";
    {
        // Desktop mode may put the Mac's resolution back (DISPLAY RESTORE): fit the monitor again, after it settled.
        std::lock_guard<std::mutex> lk(mu_);
        match_asked_ = {0, 0};
        match_pending_ = false;
        match_check_ms_ = now_ms();
    }
    if (running_.load() && !full_session_.load()) std::thread([this] { desktop_prepare_guest(false, false); }).detach();
}

std::string WindowStreamer::desktop_state_json() const {
    std::lock_guard<std::mutex> lk(desktop_mu_);
    DesktopWindow::Info i;
    if (desktop_) i = desktop_->info();
    std::ostringstream o;
    o << "{\"active\":" << (desktop_active_.load() ? "true" : "false")
      << ",\"monitors\":" << DesktopWindow::monitor_count()
      << ",\"monitor\":" << i.monitor
      << ",\"scale\":\"" << desktop::scale_name(desktop_ ? i.scale : desktop::ScaleMode::Fit) << "\""
      << ",\"fullscreen\":" << (i.fullscreen ? "true" : "false")
      << ",\"filter\":\"" << desktop::filter_name(i.filter) << "\",\"filter_used\":\"" << desktop::filter_name(i.filter_used) << "\""
      << ",\"sharpen\":" << i.sharpen << ",\"hq_filters\":" << (i.hq_filters ? "true" : "false")
      << ",\"dest\":\"" << i.dest_w << "x" << i.dest_h << "\",\"span\":" << (i.span ? "true" : "false")
      << ",\"toolbar_visible\":" << (i.toolbar_visible ? "true" : "false")
      << ",\"keys_captured\":" << (i.keys_captured ? "true" : "false")
      << ",\"focused\":" << (i.focused ? "true" : "false")
      << ",\"modifiers\":\"" << (mod_mode_ == desktop::ModifierMode::Windows ? "windows" : "mac") << "\""
      << ",\"source\":\"" << i.source_w << "x" << i.source_h << "\""
      << ",\"client\":\"" << i.client_w << "x" << i.client_h << "\""
      << ",\"frames_rendered\":" << i.frames_rendered
      << ",\"uploads\":" << i.uploads
      << ",\"gpu\":\"" << i.adapter << "\""
      << ",\"exclusive\":" << (i.exclusive ? "true" : "false")
      << ",\"tearing\":" << (i.tearing ? "true" : "false")
      << ",\"frame_stats\":" << (i.frame_stats_ok ? "true" : "false")
      << ",\"present_mode\":\"" << i.present_mode << "\""
      << ",\"vnc\":" << (vnc_live_.load() ? "true" : "false")
      << ",\"guest_resolution_changed\":" << (desk_res_changed_ ? "true" : "false") << ",\"multi\":" << multi_state_json() << "}";
    return o.str();
}

std::shared_ptr<MultiDisplay> WindowStreamer::multi_ptr() const {
    std::lock_guard<std::mutex> lk(multi_mu_);
    return multi_;
}

std::string WindowStreamer::multi_state_json() const {
    const auto m = multi_ptr();
    return m ? m->state_json() : std::string("null");
}

bool WindowStreamer::multi_route(int head, int ax, int ay, bool urgent) {
    const auto m = multi_ptr();
    return m && m->route(head, ax, ay, urgent);
}

// Called from the capture loop with the frame source (VNC framebuffer BGRX, or a screendump RGB).
void WindowStreamer::present_desktop(const uint8_t* src, int fw, int fh, int bpp, int dx0, int dy0, int dx1, int dy1) {
    std::lock_guard<std::mutex> lk(desktop_mu_);
    if (!desktop_ || !src || fw <= 0 || fh <= 0) return;
    const bool resized = fw != desk_src_w_ || fh != desk_src_h_ || desk_force_full_;
    if (bpp == 4) {
        if (resized) { dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh; }
        dx0 = std::max(dx0, 0); dy0 = std::max(dy0, 0); dx1 = std::min(dx1, fw); dy1 = std::min(dy1, fh);
        if (dx1 <= dx0 || dy1 <= dy0) return;                              // nothing changed: no work at all
        if (desktop_->upload(src, fw, fh, static_cast<size_t>(fw) * 4, dx0, dy0, dx1 - dx0, dy1 - dy0)) {
            desk_src_w_ = fw; desk_src_h_ = fh; desk_force_full_ = false;
        }
    } else {                                                                // screendump fallback: RGB -> BGRX, whole frame
        desk_scratch_.resize(static_cast<size_t>(fw) * fh * 4);
        for (size_t i = 0, n = static_cast<size_t>(fw) * fh; i < n; ++i) {
            desk_scratch_[i * 4] = src[i * 3 + 2]; desk_scratch_[i * 4 + 1] = src[i * 3 + 1]; desk_scratch_[i * 4 + 2] = src[i * 3]; desk_scratch_[i * 4 + 3] = 255;
        }
        if (desktop_->upload(desk_scratch_.data(), fw, fh, static_cast<size_t>(fw) * 4, 0, 0, fw, fh)) {
            desk_src_w_ = fw; desk_src_h_ = fh; desk_force_full_ = false;
        }
    }
}

// Guest side of the mode: Dock visible (wsm-desktop.sh), optional resolution match through the helper.
void WindowStreamer::desktop_prepare_guest(bool on, bool match_resolution) {
    std::string out;
    if (run_guest_tool(guesttool::kDesktop, on ? "on" : "off", &out, 60000) == kToolCopyFailed) {
        quick("mkdir -p ~/Library/Caches/WSM", nullptr, 15000);
        if (run_guest_tool(guesttool::kDesktop, on ? "on" : "off", &out, 60000) == kToolCopyFailed) {
            wsm::core::LogTo(root_, "window-stream.log") << "desktop mode: could not copy wsm-desktop.sh into macOS\n";
            return;
        }
    }
    if (on && match_resolution && winshot_ && winshot_->usable()) {
        int w = 0, h = 0;
        for (int i = 0; i < 20 && running_.load(); ++i) {                   // the window needs a moment to get its final size
            { std::lock_guard<std::mutex> lk(desktop_mu_); if (desktop_) { auto in = desktop_->info(); w = in.client_w; h = in.client_h; } }
            if (w > 0) break;
            Sleep(100);
        }
        if (w > 0 && h > 0 && winshot_->send_command("DISPLAY " + std::to_string(w) + " " + std::to_string(h))) desk_res_changed_ = true;
    } else if (!on && desk_res_changed_ && winshot_ && winshot_->send_command("DISPLAY RESTORE")) {
        desk_res_changed_ = false;
    }
}

// On every (re)connect: the Dock settings follow the daemon's state, so a crash in Desktop mode
// (or a stale marker) never leaves the Dock showing in rootless mode, or hidden in Desktop mode.
void WindowStreamer::desktop_sync_guest() {
    std::string out;
    run_guest_tool(guesttool::kDesktop, desktop_active_.load() ? "sync on" : "sync off", &out, 60000);
}

void WindowStreamer::desk_button(int button, bool down, int ax, int ay) {
    if (!desktop::button_name(button)) return;
    queue_events(desktop::abs_event(ax, ay));
    desk_button_only(button, down);
}

void WindowStreamer::desk_button_only(int button, bool down) {
    if (!desktop::button_name(button)) return;
    if (button < 3) {
        const uint32_t bit = 1u << button;
        std::lock_guard<std::mutex> lk(held_mu_);
        if (down) held_buttons_ |= bit; else held_buttons_ &= ~bit;
    }
    queue_events(desktop::button_event(button, down));
}

void WindowStreamer::desk_key(uint32_t vk, bool down, bool repeat) {
    std::string q = desktop::modifier_qcode(vk, mod_mode_);
    if (q.empty()) q = vk_to_qcode(vk);
    if (q.empty()) return;
    if (down && repeat) {                                                   // macOS repeats keys itself
        std::lock_guard<std::mutex> lk(held_mu_);
        if (held_keys_.count(q)) return;
    }
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (down) held_keys_[q] = vk; else held_keys_.erase(q);
    }
    if (q == "meta_l" || q == "meta_r") command_down_.store(down);
    if (vk == VK_CAPITAL && down && !repeat) desk_caps_ = !desk_caps_;
    queue_events(desktop::key_event(q, down));
}

void WindowStreamer::queue_events(const std::string& events_json, bool urgent) {
    const int64_t now = now_ms();
    last_activity_ms_.store(now);
    if (urgent) {
        last_input_ms_.store(now);
        if (events_json.find("\"down\":true") != std::string::npos) last_press_ms_.store(now);
    }
    {
        std::lock_guard<std::mutex> lk(in_mu_);
        in_q_.push_back(events_json);
    }
    in_cv_.notify_one();
}

void WindowStreamer::queue_abs(int gx, int gy, bool urgent) {
    if (canvas_) {
        // Display 1 is plugged: the tablet maps over the display the guest cursor is on, so the value is per display, and
        // a point on another display needs the cursor warped there first ('P', run by the input thread in order).
        const CanvasController::PointerStep p = canvas_->pointer(gx, gy);
        if (p.use) {
            if (p.warp)
                queue_events("P" + std::to_string(p.wx) + " " + std::to_string(p.wy) + " " + std::to_string(p.nudge_x) + " " +
                             std::to_string(p.ay), urgent);
            queue_events("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(p.ax) +
                         "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(p.ay) + "}}", urgent);
            return;
        }
    }
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= sw) gx = sw - 1;
    if (gy >= sh) gy = sh - 1;
    long ax = static_cast<long>(gx) * 32767 / (sw - 1);
    long ay = static_cast<long>(gy) * 32767 / (sh - 1);
    queue_events("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
                 "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}", urgent);
}

void WindowStreamer::input_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // Its own QMP connection, kept open: every key and click paid a connect and handshake.
    const std::string vmd = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
    wsm::core::QmpSession qmp(vmd + "\\wsm-in.sock", wsm::runtime::locate_qmp_socket(vmd));
    std::set<std::string> held_keys;
    InputCadence cadence;
    HANDLE input_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!input_timer) input_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    while (running_.load()) {
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(in_mu_);
            in_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !in_q_.empty() || !running_.load(); });
            batch.swap(in_q_);
        }
        if (batch.empty()) continue;
        for (const auto& events : synchronized_input_batches(batch)) {
            int wx = 0, wy = 0, nudge_x = 0, nudge_y = 0;
            if (parse_warp_item(events, wx, wy, nudge_x, nudge_y)) {
                // Canvas display: the cursor goes to the other display first (WARP), then a value different from the
                // last one QEMU sent (it drops a repeated one), so the movement that follows is delivered.
                const auto multi = multi_ptr();
                if (multi && multi->routed() ? multi->warp(wx, wy) : (canvas_ && canvas_->warp(wx, wy))) {
                    std::string resp;
                    qmp.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" +
                                    std::to_string(nudge_x) + "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(nudge_y) + "}}]}}",
                                resp, 3000);
                }
                continue;
            }
            const auto delay = cadence.wait_ms(events, now_ms());
            if (delay > 0) {
                LARGE_INTEGER due{}; due.QuadPart = -delay * 10000;
                if (input_timer && SetWaitableTimer(input_timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(input_timer, static_cast<DWORD>(delay + 20));
                else Sleep(static_cast<DWORD>(delay));
            }
            std::string resp;
            const auto key = input_key_code(events);
            if (!key.empty() && events.find("\"down\":true") != std::string::npos) held_keys.insert(key);
            // QEMU's main loop can stall for a moment (disk I/O on a slow drive, a busy guest):
            // wait longer for the acknowledgement and try again. The rest of the batch is never
            // dropped: it used to be (break), together with the key releases queued in it, so
            // letters went missing and keys stayed down in macOS ("the keyboard is stuck").
            const std::string cmd = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + events + "]}}";
            bool delivered = qmp.execute(cmd, resp, 3000);
            for (int retry = 0; !delivered && retry < 2 && running_.load(); ++retry) {
                Sleep(50);
                delivered = qmp.execute(cmd, resp, 3000);
            }
            if (!delivered) {
                wsm::core::LogTo(root_, "window-stream.log")
                    << "input-send-event not acknowledged after retries: " << resp.substr(0, 200) << "\n";
                continue;   // a key release follows in the queue; nothing is thrown away
            }
            if (!key.empty() && events.find("\"down\":false") != std::string::npos) held_keys.erase(key);
            cadence.delivered(events, now_ms());
            if (events.find("\"down\"") != std::string::npos) {
                // Capture after delivery, not before QEMU receives the click/key.
                diag_wait_.store(true); cap_kick_.store(true); cap_cv_.notify_one();
            }
        }
    }
    if (input_timer) CloseHandle(input_timer);
}

bool WindowStreamer::on_mouse_move(const proto::InputMouseMoveEvent& ev) {
    last_user_ms_.store(now_ms());   // real keyboard/mouse input from the PC (host governor and idle pause)
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    int gx = g.x + ev.x;
    if (g.wid == kMenuBarWid) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ev.y >= menubar_h_ || ev.x < kMenuBarPadL) return true;
        gx = g.x + ev.x - kMenuBarPadL;
        if (menubar_x1_ > menubar_x0_) gx = std::min(gx, menubar_x1_);
    }
    // Hover alone stays on VNC (no screendump churn), but right after a click, key or scroll
    // the pointer is usually walking through a menu or popover: keep frames fast meanwhile.
    queue_abs(gx, g.y + ev.y, now_ms() - last_press_ms_.load() < 2500);
    return true;
}

bool WindowStreamer::on_mouse_button(const proto::InputMouseButtonEvent& ev) {
    last_user_ms_.store(now_ms());   // real keyboard/mouse input from the PC (host governor and idle pause)
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    if (ev.button > 2) return true;
    const uint32_t bit = 1u << ev.button;
    if (g.wid == kMenuBarWid && ev.pressed) menubar_click_ms_.store(now_ms());
    release_held_input(false, {}, static_cast<int>(ev.button));
    if (!ev.pressed && (suppressed_buttons_.fetch_and(~bit) & bit)) return true;
    int gx = g.x + ev.x;
    if (g.wid == kMenuBarWid) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ev.y >= menubar_h_ || ev.x < kMenuBarPadL) return true;
        gx = g.x + ev.x - kMenuBarPadL;
        if (menubar_x1_ > menubar_x0_) gx = std::min(gx, menubar_x1_);
    }
    if (ev.pressed && !focus_guest_window(g, true, gx, g.y + ev.y)) {
        suppressed_buttons_.fetch_or(bit); return true;
    }
    if (ev.pressed && ev.button == 0 && app_layer(g.layer) && ev.x >= 0 && ev.x < 90 && ev.y >= 0 && ev.y < 44) {
        std::lock_guard<std::mutex> lk(mu_);   // the red close button area of the title bar
        user_close_ms_[g.pid] = now_ms();
    }
    queue_abs(gx, g.y + ev.y);
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (ev.pressed) held_buttons_ |= bit;
        else held_buttons_ &= ~bit;
    }
    const char* b = ev.button == 1 ? "right" : ev.button == 2 ? "middle" : "left";
    queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"button\":\"" + b + "\"}}");
    return true;
}

bool WindowStreamer::on_scroll(const proto::InputScrollEvent& ev) {
    last_user_ms_.store(now_ms());   // real keyboard/mouse input from the PC (host governor and idle pause)
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    release_held_input(false);
    if (!focus_guest_window(g, true, g.x + ev.x, g.y + ev.y)) return true;
    queue_abs(g.x + ev.x, g.y + ev.y);
    // Sideways scrolling: QEMU's USB tablet has one wheel only (no AC Pan), and macOS scrolls
    // sideways for Shift + wheel. Windows' "right" is the wheel's "down" with Shift held.
    const bool sideways = ev.delta_x != 0.0f && ev.delta_y == 0.0f;
    float& remainder = sideways ? hwheel_remainder_ : wheel_remainder_;
    remainder += sideways ? -ev.delta_x : ev.delta_y;
    int steps = static_cast<int>(remainder);
    remainder -= steps;
    if (steps == 0) return true;
    bool add_shift = false;
    if (sideways) {
        std::lock_guard<std::mutex> lk(held_mu_);
        add_shift = !held_keys_.count("shift") && !held_keys_.count("shift_r");
    }
    // The input thread waits for the keyboard's report before the wheel's, and back (InputCadence).
    if (add_shift) queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}");
    const char* b = steps > 0 ? "wheel-up" : "wheel-down";
    // One queued item, and one HID report, per notch: macOS barely scrolls for a report that
    // carries several (see synchronized_input_batches).
    for (int i = 0; i < std::abs(steps); ++i)
        queue_events(std::string("W{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") + b +
                     "\"}},{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + b + "\"}}");
    if (add_shift) queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}");
    return true;
}

// Releases in the runtime what it holds but Windows no longer does (all = everything held).
void WindowStreamer::release_held_input(bool all, const std::string& except_key, int except_button) {
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    std::vector<std::string> keys;
    std::vector<const char*> buttons;
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        for (auto it = held_keys_.begin(); it != held_keys_.end();) {
            if (it->first != except_key && (all || !down(static_cast<int>(it->second)))) {
                keys.push_back(it->first);
                it = held_keys_.erase(it);
            } else {
                ++it;
            }
        }
        // GetAsyncKeyState reads the physical buttons; Windows' button swap maps them.
        const bool swap = GetSystemMetrics(SM_SWAPBUTTON) != 0;
        const int vks[3] = {swap ? VK_RBUTTON : VK_LBUTTON, swap ? VK_LBUTTON : VK_RBUTTON, VK_MBUTTON};
        const char* names[3] = {"left", "right", "middle"};
        for (int b = 0; b < 3; ++b) {
            if (!(held_buttons_ & (1u << b)) || b == except_button || (!all && down(vks[b]))) continue;
            held_buttons_ &= ~(1u << b);
            buttons.push_back(names[b]);
        }
    }
    for (const auto& q : keys) {
        if (q == "meta_l" || q == "meta_r") command_down_.store(false);
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    }
    for (const char* b : buttons)
        queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"") + b + "\"}}");
}

void WindowStreamer::on_focus_lost() {
    release_held_input(true);
    release_resize_drag("focus lost", true);
    // Focus left WSM for another Windows app (WS_EX_NOACTIVATE menu/bar clicks never trigger
    // this): hide the hover bar at once and dismiss an open macOS menu so it
    // does not stay floating topmost over other Windows apps.
    focused_host_id_.store(0);
    bool has_menu = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [wid, g] : wins_) {
            // Menus only: Esc for a panel or overlay that floats all the time would reach the app itself.
            if (wid != kMenuBarWid && (g.menubar_child || g.layer == 101)) { has_menu = true; break; }
        }
    }
    if (has_menu) {
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"esc\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"esc\"}}}");
    }
}

bool WindowStreamer::on_key(const proto::InputKeyEvent& ev) {
    last_user_ms_.store(now_ms());   // real keyboard/mouse input from the PC (host governor and idle pause)
    if ((ev.window_id & kIdBase) == 0) return false;
    std::string q = vk_to_qcode(ev.vk_code);
    if (q.empty()) return true;
    // Windows' auto-repeat (another key-down ~30 times a second while held): macOS repeats keys
    // itself. Forwarding them queued a 10 ms keyboard slot each, so the release of a held arrow
    // or Backspace waited behind them and the cursor ran on after the key was let go.
    if (ev.pressed && ev.repeat) {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (held_keys_.count(q)) return true;
    }
    release_held_input(false, q);
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (ev.pressed) held_keys_[q] = ev.vk_code;
        else held_keys_.erase(q);
    }
    if (q == "meta_l" || q == "meta_r") command_down_.store(ev.pressed != 0);
    if (ev.pressed && command_down_.load() && (q == "w" || q == "q")) {
        // Command+W / Command+Q: the frontmost app (top normal window) is being closed.
        std::lock_guard<std::mutex> lk(mu_);
        const GuestWin* top = nullptr;
        for (const auto& [wid, w] : wins_) if (app_layer(w.layer) && (!top || w.z > top->z)) top = &w;
        if (top) user_close_ms_[top->pid] = now_ms();
    }
    queue_events(std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    return true;
}

void WindowStreamer::debug_key(const std::string& q) {
    for (char c : q) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return;
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
}

int WindowStreamer::hit_caption(uint64_t window_id, int x, int y) {
    GuestWin g;
    if (!lookup(window_id, g)) return 0;
    {
        std::lock_guard<std::mutex> lock(frame_mu_);
        if (auto it = frames_by_win_.find(g.wid); it != frames_by_win_.end() && g.w > 0 && g.h > 0 &&
            x >= 0 && y >= 0 && x < g.w && y < g.h && !it->second.px.empty()) {
            const auto& frame = it->second;
            const int px = std::clamp(x * frame.w / g.w, 0, frame.w - 1);
            const int py = std::clamp(y * frame.h / g.h, 0, frame.h - 1);
            if (frame.px[(static_cast<size_t>(py) * frame.w + px) * 4 + 3] < 16) return HTTRANSPARENT;
        }
    }
    if (!app_layer(g.layer)) return 0;
    // The traffic lights are the compositor's (AX rects from the helper, set_window_lights), hit-tested before this runs. A
    // window without AX buttons (Electron, Catalyst, an old helper) gets none, and its own pixels are clicked as pointer input.

    if (y < 0 || y >= 52 || x < 80 || x >= g.w - 8) return 0;   // title band; traffic lights excluded
    // Top window-chrome strip: always draggable on Windows even over rich content such as
    // maps, photos or Tahoe Liquid Glass toolbars. Plain clicks still go to the app.
    if (y < 24) return 2;  // HTCAPTION
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(g.wid);
    if (it == frames_by_win_.end() || g.w <= 0 || g.h <= 0 || it->second.px.empty()) return 0;
    const Frame& f = it->second;
    const int px = std::clamp(x * f.w / g.w, 0, f.w - 1);   // frame pixels, not points
    const int py = std::clamp(y * f.h / g.h, 0, f.h - 1);
    // Lower toolbar band (24..52): grab wherever nothing sharp is drawn (plain title bar,
    // glass toolbar or window title text) while leaving buttons and drag-able tabs to macOS.
    const uint8_t* c = &f.px[(static_cast<size_t>(py) * f.w + px) * 4];
    auto px_at = [&](int xx, int yy) { return &f.px[(static_cast<size_t>(yy) * f.w + xx) * 4]; };
    auto diff = [](const uint8_t* a, const uint8_t* b) {
        return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
    };
    // 1. Smooth: no edge between neighbouring pixels (icons, glyphs and outlines have edges).
    bool smooth = true;
    for (int dy = -5; dy <= 5 && smooth; ++dy) {
        int yy = py + dy;
        if (yy < 0 || yy + 1 >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = px + dx;
            if (xx < 0 || xx + 1 >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            if (diff(q, px_at(xx + 1, yy)) > 8 || diff(q, px_at(xx, yy + 1)) > 8) { smooth = false; break; }
        }
    }
    if (smooth) return 2;  // HTCAPTION
    // 2. The window's title: grey anti-aliased text on mostly plain bar.
    int plain = 0, total = 0;
    for (int dy = -5; dy <= 5; ++dy) {
        int yy = py + dy;
        if (yy < 0 || yy >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = px + dx;
            if (xx < 0 || xx >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            ++total;
            if (diff(q, c) <= 6) { ++plain; continue; }
            bool grey = std::abs(q[0] - q[1]) <= 10 && std::abs(q[1] - q[2]) <= 10;
            if (!grey) return 0;
        }
    }
    if (total == 0 || plain * 2 < total) return 0;   // mostly bar, at most some text
    return 2;  // HTCAPTION
}

void WindowStreamer::dump_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // A QMP connection kept open (a new one per screendump cost a handshake per frame), on wsm-cap.sock: shared with
    // the canvas display (cap_qmp_), which QmpSession serializes.
    wsm::core::QmpSession& qmp = *cap_qmp_;
    std::vector<uint8_t> px;
    while (running_.load()) {
        {
            // Only while the capture loop asked within the last half second.
            std::unique_lock<std::mutex> lk(dump_mu_);
            dump_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] {
                return !running_.load() || (now_ms() - dump_wanted_ms_.load() < 500 && dump_seq_ == dump_taken_);
            });
            if (!running_.load()) break;
            if (now_ms() - dump_wanted_ms_.load() >= 500 || dump_seq_ != dump_taken_) continue;
        }
        std::string err;
        const int64_t td = now_ms();
        if (!qmp.capture_screendump_ppm(ppm_path_, err)) { Sleep(300); continue; }
        diag_dump_ms_.store(now_ms() - td);
        std::ifstream f(ppm_path_, std::ios::binary);
        if (!f) { Sleep(50); continue; }
        std::string magic; int w = 0, h = 0, maxv = 0;
        f >> magic >> w >> h >> maxv;
        f.get();
        if (magic != "P6" || w <= 0 || h <= 0) { Sleep(50); continue; }
        px.resize(static_cast<size_t>(w) * h * 3);
        f.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size()));
        if (!f) { Sleep(20); continue; }
        {
            std::lock_guard<std::mutex> lk(dump_mu_);
            dump_px_.swap(px);
            dump_w_ = w; dump_h_ = h;
            ++dump_seq_;
        }
        dump_cv_.notify_all();
    }
}

void WindowStreamer::fit_offscreen_windows() {
    struct Fit { uint32_t wid, pid; int x, y, w, h, z; };
    std::vector<Fit> todo;
    std::vector<FocusBounds> all;
    int sw = 0, sh = 0, top_limit = 0;
    const bool canvas_plugged = canvas_ && canvas_->plugged();
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Not while the user is busy in the runtime: the drag uses the same pointer.
        if (now_ms() - last_input_ms_.load() < 1500) return;
        {
            std::lock_guard<std::mutex> hk(held_mu_);
            if (held_buttons_) return;
        }
        sw = screen_w_; sh = screen_h_;
        top_limit = menubar_h_ > 0 ? menubar_h_ : 30;
        std::map<uint32_t, int> per_pid;
        for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid && w.layer == 0) per_pid[w.pid]++;
        for (auto it = fitted_.begin(); it != fitted_.end();) it = wins_.count(*it) ? std::next(it) : fitted_.erase(it);
        for (const auto& [wid, w] : wins_) {
            if (wid == kMenuBarWid) continue;
            all.push_back({w.x, w.y, w.w, w.h, w.z});
            // One app window only: its Windows position is kept through the app's offset.
            if (w.layer != 0 || fitted_.count(wid) || per_pid[w.pid] != 1 || now_ms() - w.changed_ms < 800) continue;
            if (canvas_plugged && w.x + w.w > sw) continue;      // on (or reaching into) the canvas display: its business
            if (w.h > sh - top_limit || w.w > sw || w.y + w.h <= sh) continue;
            todo.push_back({wid, w.pid, w.x, w.y, w.w, w.h, w.z});
        }
        for (const auto& f : todo) fitted_.insert(f.wid);
    }
    for (const auto& f : todo) {
        const auto point = visible_title_point({f.x, f.y, f.w, f.h, f.z}, all, sw, sh);
        if (!point) continue;
        const int dy = std::max(top_limit, sh - f.h - 8) - f.y;   // up, fully on screen
        if (dy >= 0) continue;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = wins_.find(f.wid); it != wins_.end()) {
                auto o = offset_of(it->second);
                o.second -= dy;                    // the Windows window doesn't move
                offsets_.set(f.wid, f.pid, o, own_offset(it->second));
            }
        }
        queue_abs(point->first, point->second);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_abs(point->first, point->second + dy / 2);
        queue_abs(point->first, point->second + dy);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
    }
}

void WindowStreamer::menubar_loop() {
    int64_t hover_until = 0;
    int64_t last_fit = 0;
    int64_t edge_since = 0, edge_last = 0;   // pointer resting against the top edge (no room above the window)
    while (running_.load()) {
        Sleep(40);
        if (!desktop_active_.load() && now_ms() - last_fit > 1000) { last_fit = now_ms(); fit_offscreen_windows(); }
        const uint64_t fid = focused_host_id_.load();
        const float k = compositor_.ui_scale();
        POINT cur{};
        GetCursorPos(&cur);
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        // Before taking mu_: the compositor's lock is held while it moves windows, and a move
        // calls back into this class (mu_). Asking it under mu_ deadlocked both (wsmd hung).
        int left = 0, top = 0, right = 0, bottom = 0;
        const bool have_rect = fid && compositor_.window_screen_rect(fid, left, top, right, bottom);
        std::lock_guard<std::mutex> lk(mu_);
        const bool shown = menubar_pid_ != 0;
        auto hide = [&]() {
            if (!shown) return;
            compositor_.destroy_window(kIdBase | kMenuBarWid);
            wins_.erase(kMenuBarWid);
            menubar_pid_ = 0;
        };
        auto it = fid ? wins_.find(static_cast<uint32_t>(fid & 0xFFFFFFFFu)) : wins_.end();
        if (it == wins_.end() || !app_layer(it->second.layer) || menubar_h_ <= 0 || menubar_x1_ <= menubar_x0_) { hide(); continue; }
        const GuestWin& g = it->second;
        // The app window as it is on the Windows desktop (wherever the user dragged it).
        if (!have_rect) { hide(); continue; }
        const int bar_h_px = static_cast<int>(std::lround(menubar_h_ * k));
        // Room above the window: the bar sits right above it and shows only while the pointer
        // is in that space, never over the window. No room (window at the top of the screen):
        // pushing the pointer against the top edge shows it, as macOS does in full screen.
        const bool room = top - wa.top >= bar_h_px;
        const int strip_top = room ? top - bar_h_px : wa.top;
        const int strip_bottom = strip_top + bar_h_px;
        const int bar_x = static_cast<int>(std::lround(left / k));
        const int bar_y = static_cast<int>(std::lround(strip_top / k));
        const int host_w = std::max(1, static_cast<int>(std::lround((right - left) / k)));
        const int width = std::min(g.w, host_w);
        const int bar_right = left + static_cast<int>(std::lround(width * k));
        bool over_space = cur.x >= left && cur.x < right &&
                          (room ? (cur.y >= strip_top && cur.y < top) : (cur.y >= wa.top && cur.y <= wa.top + 1));
        // No room above (maximized window): the bar would cover the app's own toolbar, tabs and
        // address field, which sit at the very top. Show it only when the pointer rests against
        // the top edge, not every time it passes there on its way to the toolbar (#141).
        if (!room && over_space && !shown) {
            if (!edge_since || now_ms() - edge_last > 200) edge_since = now_ms();   // a new visit
            edge_last = now_ms();
            over_space = now_ms() - edge_since >= 450;
        }
        const bool over_bar = shown && cur.x >= left && cur.x < bar_right && cur.y >= strip_top && cur.y < strip_bottom;
        const bool over_zone = over_space || over_bar;
        bool menus_open = false;
        for (const auto& [wid, w] : wins_) menus_open |= w.menubar_child;
        const int64_t t = now_ms();
        if (over_zone || menus_open || t - menubar_click_ms_.load() < 600) hover_until = t + 250;
        if (t > hover_until) { hide(); continue; }
        // Show, or follow the window / the app's menus.
        const int skirt = (room && width >= 120) ? 44 : 0;
        const int bar_total_h = menubar_h_ + skirt;
        const std::pair<int, int> want_off{bar_x - menubar_x0_, bar_y};
        auto bar = wins_.find(kMenuBarWid);
        const bool changed = bar == wins_.end() || menubar_pid_ != g.pid || menubar_off_ != want_off ||
                             bar->second.x != menubar_x0_ || bar->second.w != width || bar->second.h != bar_total_h;
        if (!changed) continue;
        if (menubar_pid_ != g.pid && shown) { compositor_.destroy_window(kIdBase | kMenuBarWid); wins_.erase(kMenuBarWid); }
        menubar_pid_ = g.pid;
        menubar_off_ = want_off;
        GuestWin& b = wins_[kMenuBarWid];
        b.wid = kMenuBarWid; b.pid = g.pid; b.layer = 25; b.owner = g.owner; b.bundle = g.bundle;
        b.x = menubar_x0_; b.y = 0; b.w = width; b.h = bar_total_h;
        b.z = 1 << 30;                    // in front of everything in the runtime, like the real bar
        b.changed_ms = 0; b.last_hash = 0;
        sync_host_window(b);
        for (auto& [wid, w] : wins_) if (w.menubar_child) sync_host_window(w);
    }
}

// The pointer drag holds the Mac's left button. Called from the capture loop's tick, on focus loss and at stop: if
// the drag should be over (window gone, Windows' size loop ended without phase 2, absurdly long) the button is let go.
void WindowStreamer::release_resize_drag(const char* why, bool force) {
    uint64_t wid = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!drag_guard_.active) return;
        if (!force) {
            const bool alive = wins_.count(static_cast<uint32_t>(drag_guard_.window & 0xFFFFFFFFu)) != 0;
            const bool down = (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
            why = [&]() -> const char* {
                switch (drag_guard_.check(now_ms(), alive, down)) {
                    case resize::DragRelease::WindowGone: return "window gone";
                    case resize::DragRelease::ButtonUp: return "windows button already up";
                    case resize::DragRelease::TooLong: return "timeout";
                    default: return nullptr;
                }
            }();
            if (!why) return;
        }
        wid = drag_guard_.window;
        drag_guard_.end();
        if (resize_window_ == wid) resize_window_ = 0;
        resize_end_ms_ = now_ms();
    }
    queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
    wsm::core::LogTo(root_, "window-stream.log") << "resize drag " << wid << ": released the Mac button (" << why << ")\n";
}

void WindowStreamer::on_resize_drag(uint64_t window_id, int phase, int edge, int x, int y, int w, int h) {
    // macOS resizes its own window: the pointer presses on the window's edge, follows the
    // Windows edge, and releases with it. Live, native resizing with the app's own minimum and
    // fixed sizes; no Accessibility permission needed. Points are 1 pt inside the edge (macOS'
    // resize band straddles it), so a window that can't be resized only gets a click on its
    // border.
    GuestWin g;
    if (!lookup(window_id, g) || !app_layer(g.layer) || g.w <= 2 || g.h <= 2) return;
    std::pair<int, int> off{0, 0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto it = wins_.find(g.wid); it != wins_.end()) off = offset_of(it->second);
    }
    static const bool live_ax = [] {
        char v[8]{};
        return GetEnvironmentVariableA("WSM_LIVE_RESIZE", v, sizeof(v)) > 0 && _stricmp(v, "ax") == 0;
    }();
    if (live_ax && winshot_ && winshot_->ax() && w >= 40 && h >= 40) {
        // Accessibility sets the frame directly: no pointer press on the Mac edge, exact sizes, and only the
        // newest size goes once the previous one is done (the Windows edge never waits behind a queue).
        Place p;
        p.wid = g.wid;
        p.x = x - off.first; p.y = y - off.second; p.w = w; p.h = h;
        p.has_host = true; p.host_x = x; p.host_y = y;
        bool start = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (phase == 0) resize_window_ = window_id;          // live frames while it grows (capture_loop)
            const int dropped = live_place_.dropped();
            start = live_place_.submit(p);
            if (live_place_.dropped() != dropped) stats_asked(g.wid, w, h, true);
            if (phase == 2) {
                resize_window_ = 0;
                resize_end_ms_ = now_ms();
                last_press_ms_ = now_ms();
            }
        }
        if (start) std::thread([this, p] { live_place_loop(p); }).detach();
        return;
    }
    const bool left = edge == WMSZ_LEFT || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_TOPLEFT;
    const bool right = edge == WMSZ_RIGHT || edge == WMSZ_BOTTOMRIGHT || edge == WMSZ_TOPRIGHT;
    const bool bottom = edge == WMSZ_BOTTOM || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_BOTTOMRIGHT;
    const bool top = edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT;
    if (!left && !right && !bottom && !top) return;
    const bool corner = (left || right) && (top || bottom);
    // The top edge: macOS's resize band at the very top of the title bar (its first point).
    auto grab = [&](int rx, int ry, int rw, int rh, int& px, int& py) {
        // On macOS Tahoe's continuous rounded corners (~26 pt radius), the outer square corner
        // of the bounding box lies outside the window; inset corner drags onto the curved edge.
        const int inset = corner ? std::min({7, rw / 4, rh / 4}) : 0;
        px = left ? rx + inset : right ? rx + rw - 1 - inset : rx + rw / 2;
        py = top ? ry + inset : bottom ? ry + rh - 1 - inset : ry + rh / 2;
    };
    int px = 0, py = 0;
    if (phase == 0) {
        grab(g.x, g.y, g.w, g.h, px, py);
        {
            std::lock_guard<std::mutex> lk(mu_);
            resize_anchor_ = {px, py};
            resize_window_ = window_id;
        }
        queue_abs(px, py);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        {
            std::lock_guard<std::mutex> lk(mu_);
            drag_guard_.begin(window_id, now_ms());   // the button is down: release_resize_drag() lets it go
        }
        // The first Windows step usually already moved the edge.
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        if (resize_window_ != window_id) return;
        drag_guard_.touch(now_ms());
    }
    // Target rectangle in runtime coordinates (the Windows window sits at runtime + offset).
    stats_asked(g.wid, w, h);
    grab(x - off.first, y - off.second, w, h, px, py);
    queue_abs(px, py);
    if (phase == 2) {
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        {
            std::lock_guard<std::mutex> lk(mu_);
            drag_guard_.end();
            resize_window_ = 0;
            resize_end_ms_ = now_ms();
            last_press_ms_ = now_ms();   // fast frames while the app redraws at its new size
        }
        // The pointer drag can end a few points short (the last move still on its way, an app that
        // sizes in steps): with Accessibility the final frame is then set exactly, once the drag has
        // settled (request_place waits). The app's own limits still win; the reply says what it took.
        if (winshot_ && winshot_->ax() && w >= 40 && h >= 40) {
            Place p;
            p.wid = g.wid;
            p.x = x - off.first; p.y = y - off.second; p.w = w; p.h = h;
            p.has_host = true; p.host_x = x; p.host_y = y;
            request_place(p);
        }
    }
}

void WindowStreamer::chrome_mark(uint32_t wid, int delay_ms) {
    if (!winshot_) return;
    { std::lock_guard<std::mutex> lk(chrome_mu_); chrome_due_[wid] = now_ms() + delay_ms; }
    chrome_cv_.notify_one();
}

void WindowStreamer::on_traffic_light(uint64_t window_id, int action) {
    const uint32_t wid = static_cast<uint32_t>(window_id & 0xffffffffu);
    const char* what = action == 0 ? "close" : action == 1 ? "min" : action == 3 ? "restore" : nullptr;
    if (!what || !winshot_) return;
    if (action == 0) {
        GuestWin g;
        if (lookup(window_id, g)) { std::lock_guard<std::mutex> lk(mu_); user_close_ms_[g.pid] = now_ms(); }   // a close the user asked for
    }
    { std::lock_guard<std::mutex> lk(chrome_mu_); press_q_.emplace_back(wid, what); }
    chrome_cv_.notify_one();
}

void WindowStreamer::chrome_loop() {
    auto log = [this](const std::string& m) { wsm::core::LogTo(root_, "window-stream.log") << m << "\n"; };
    while (running_.load()) {
        uint32_t ask_wid = 0;
        std::pair<uint32_t, std::string> press;
        bool have_press = false;
        {
            std::unique_lock<std::mutex> lk(chrome_mu_);
            for (;;) {
                if (!running_.load()) return;
                if (!press_q_.empty()) { press = press_q_.front(); press_q_.pop_front(); have_press = true; break; }
                const int64_t now = now_ms();
                int64_t next = 0;
                for (const auto& [w, due] : chrome_due_) {
                    if (due <= now) { ask_wid = w; break; }
                    if (!next || due < next) next = due;
                }
                if (ask_wid) { chrome_due_.erase(ask_wid); break; }
                if (next) chrome_cv_.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(1, next - now)));
                else chrome_cv_.wait(lk);
            }
        }
        if (!winshot_ || !winshot_->winbtn()) { if (ask_wid) chrome_tries_.erase(ask_wid); continue; }
        if (have_press) {
            std::string why;
            const bool ok = winshot_->press(press.first, press.second, &why);
            log("lights: " + press.second + " " + std::to_string(press.first) + (ok ? " ok" : " FAILED: " + why));
            if (press.second == "restore" && ok) chrome_mark(press.first, 500);   // the window is back: its lights again
            continue;
        }
        winshot::ChromeReply r;
        std::string why;
        const uint64_t id = kIdBase | ask_wid;
        GuestWin g;
        if (!lookup(id, g) || !app_layer(g.layer)) continue;
        if (winshot_->chrome(ask_wid, r, &why)) {
            chrome_tries_.erase(ask_wid);
            wsm::lights::Lights l;
            l.active = r.active;
            bool all = true;
            for (int i = 0; i < 3; ++i) {
                l.r[i] = {r.rect[i][0], r.rect[i][1], r.rect[i][2], r.rect[i][3]};
                all = all && r.present[i];
            }
            l.valid = all && wsm::lights::complete([&] { auto t = l; t.valid = true; return t; }());
            if (!l.valid && chrome_nobtn_.insert(ask_wid).second)
                log("lights: window " + std::to_string(ask_wid) + " (" + g.owner + ") has no AX traffic-light buttons: the Mac title bar is clicked as pointer input");
            if (l.valid) chrome_nobtn_.erase(ask_wid);
            compositor_.set_window_lights(id, l);
        } else if (++chrome_tries_[ask_wid] < 4) {
            chrome_mark(ask_wid, 400);   // e.g. just restored from minimised, or the app is still laying itself out
        } else {
            chrome_tries_.erase(ask_wid);
            log("lights: window " + std::to_string(ask_wid) + ": " + why);
        }
    }
}

bool WindowStreamer::on_window_action(const proto::WindowActionEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return (ev.window_id & kIdBase) != 0;
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus)) {
        release_held_input(false);
        if (app_layer(g.layer)) {
            const uint64_t before = focused_host_id_.exchange(ev.window_id);
            host_focus_ms_.store(now_ms());
            chrome_mark(g.wid, 200);                                                 // its lights turn coloured
            if (before && before != ev.window_id) chrome_mark(static_cast<uint32_t>(before & 0xffffffffu), 200);   // and the old one's grey
        }
        if (app_layer(g.layer)) { std::lock_guard<std::mutex> lk(mu_); offsets_.focus(g.wid); }   // its menus open at it
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus) && app_layer(g.layer) && !g.bundle.empty()) {
        // A real pointer press can focus naturally; injecting another click first
        // would turn an ordinary title-bar click into a double-click.
        if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000)) focus_guest_window(g);
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Move)) {
        // Moved natively on Windows: the runtime window stays put; remember the new offset
        // so later geometry updates from the runtime keep the Windows position.
        if (app_layer(g.layer)) {
            std::lock_guard<std::mutex> lk(mu_);
            if (resize_window_) return true;   // an edge drag moves the Mac window too: not a move of its own
            const auto before = offsets_.get(g.wid, g.pid, g.owner_wid, own_offset(g));
            const std::pair<int, int> now{ev.arg1 - g.x, ev.arg2 - g.y};
            // Only this window (and the app's menus): the app's other windows stay where they are.
            offsets_.set(g.wid, g.pid, now, own_offset(g));
            // Its sheets, dialogs and panels move with it (as on the Mac), and theirs with them.
            if (before != now) {
                std::vector<uint32_t> parents{g.wid};
                for (size_t i = 0; i < parents.size() && i < 64; ++i)
                    for (auto& [ow, o] : wins_)
                        if (o.owner_wid == parents[i] && ow != g.wid) {
                            parents.push_back(ow);
                            offsets_.set(ow, o.pid, now, own_offset(o));
                            sync_host_window(o);
                        }
                offsets_.set(g.wid, g.pid, now, own_offset(g));   // the app's offset: the moved window's
            }
        }
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Maximize) ||
        ev.action == static_cast<uint32_t>(proto::WindowActionKind::Restore)) {
        // WSM's fullscreen (green button, F11) started or ended.
        if (app_layer(g.layer)) set_host_fullscreen(g, ev.action == static_cast<uint32_t>(proto::WindowActionKind::Maximize));
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Resize)) {
        // Windows gave the window a new size itself (Snap, Maximize, Move and resize from the
        // window menu): the Mac window takes that size, staying on the runtime's screen. The
        // Windows window keeps its place (its WM_MOVE already set the offset).
        if (!app_layer(g.layer) || ev.arg1 < 40 || ev.arg2 < 40) return true;
        int sw = 0, sh = 0, top = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (resize_window_ || now_ms() - resize_end_ms_ < 1000 || host_fullscreen_.count(g.wid)) return true;
            sw = screen_w_; sh = screen_h_;
            top = menubar_h_ > 0 ? menubar_h_ : 30;
        }
        if (std::abs(ev.arg1 - g.w) <= 4 && std::abs(ev.arg2 - g.h) <= 4) return true;
        Place p;
        p.wid = g.wid;
        if (canvas_) {
            // A window WSM arranged on the canvas display keeps to it (clamped there, not to display 0's screen); the
            // canvas lays the others out around its new size.
            if (const auto r = canvas_->resize_target(g.wid, g.x, g.y, ev.arg1, ev.arg2)) {
                p.x = r->x; p.y = r->y; p.w = r->w; p.h = r->h;
                request_place(p);
                return true;
            }
        }
        p.w = std::min(ev.arg1, sw);
        p.h = std::min(ev.arg2, sh - top);
        p.x = std::clamp(g.x, 0, std::max(0, sw - p.w));
        p.y = std::clamp(g.y, top, std::max(top, sh - p.h));
        request_place(p);
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Close)) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            user_close_ms_[g.pid] = now_ms();
        }
        // Focus the window in the runtime (click its title bar), then Command+W.
        queue_abs(g.x + g.w / 2, g.y + 8);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
    }
    return true;
}

void WindowStreamer::set_host_fullscreen(const GuestWin& g, bool on) {
    const uint64_t id = kIdBase | g.wid;
    Place p;
    p.wid = g.wid;
    p.has_host = true;
    if (on) {
        // Fill the runtime's screen below its menu bar, shown 1:1 on the monitor. Menus and
        // sheets of the app then open where the monitor shows them.
        int l = 0, t = 0, r = 0, b = 0;
        const float k = compositor_.ui_scale();
        if (compositor_.window_screen_rect(id, l, t, r, b)) { p.host_x = std::lround(l / k); p.host_y = std::lround(t / k); }
        std::lock_guard<std::mutex> lk(mu_);
        if (host_fullscreen_.count(g.wid)) return;
        std::pair<int, int> off{0, 0};
        if (auto it = wins_.find(g.wid); it != wins_.end()) off = offset_of(it->second);
        host_fullscreen_[g.wid] = {g.x, g.y, g.w, g.h, g.x + off.first, g.y + off.second};
        const int top = menubar_h_ > 0 ? menubar_h_ : 30;
        p.x = 0; p.y = top; p.w = screen_w_; p.h = screen_h_ - top;
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = host_fullscreen_.find(g.wid);
        if (it == host_fullscreen_.end()) return;
        const SavedFrame s = it->second;
        host_fullscreen_.erase(it);
        p.x = s.x; p.y = s.y; p.w = s.w; p.h = s.h;
        p.host_x = s.host_x; p.host_y = s.host_y;
    }
    request_place(p);
}

void WindowStreamer::live_place_loop(Place p) {
    for (;;) {
        if (!running_.load() || !winshot_) { std::lock_guard<std::mutex> lk(mu_); while (live_place_.done()) {} return; }
        stats_asked(p.wid, p.w, p.h);
        GuestWin g;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = wins_.find(p.wid); it != wins_.end()) {
                g = it->second; have = true;
                offsets_.set(g.wid, g.pid, {p.host_x - p.x, p.host_y - p.y}, own_offset(g));   // the Windows window stays put
            }
        }
        WinshotClient::Placed got;
        if (have && winshot_->place(p.wid, p.x, p.y, p.w, p.h, got, nullptr, 1000)) {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = wins_.find(p.wid); it != wins_.end()) {
                it->second.x = got.x; it->second.y = got.y; it->second.w = got.w; it->second.h = got.h;
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        auto next = live_place_.done();
        if (!next) return;
        p = *next;
    }
}

void WindowStreamer::request_place(const Place& p) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool replaced = place_req_.count(p.wid) != 0;
        place_req_[p.wid] = p;
        if (replaced) stats_asked(p.wid, p.w, p.h, true);   // the older size is never sent: only the newest
        if (place_busy_) return;
        place_busy_ = true;
    }
    std::thread([this] {
        for (;;) {
            // Windows sends a few sizes in a row (Snap animates): act on the last one. With Accessibility
            // a placement takes tens of milliseconds, so a shorter wait; the pointer fallback costs
            // seconds per attempt and waits longer for the final size.
            Sleep(winshot_ && winshot_->ax() ? 60 : 150);
            Place next;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (place_req_.empty() || !running_.load()) { place_req_.clear(); place_busy_ = false; return; }
                next = place_req_.begin()->second;
                place_req_.erase(place_req_.begin());
            }
            stats_asked(next.wid, next.w, next.h);
            drag_place(next);
        }
    }).detach();
}

void WindowStreamer::drag_place(const Place& p) {
    // With the Accessibility permission, wsm_winshot sets the frame in one step (PLACE): exact, and
    // done in tens of milliseconds. Without it the window's edges are dragged with the pointer, as
    // a person would: about half a second per edge, and an app may round or refuse sizes.
    for (int i = 0; i < 40; ++i) {
        std::lock_guard<std::mutex> hk(held_mu_);
        if (!held_buttons_) break;
        if (i == 39) return;
        Sleep(50);
    }
    GuestWin g;
    int sw = 0, sh = 0;
    std::pair<int, int> off{0, 0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = wins_.find(p.wid);
        if (it == wins_.end() || resize_window_) return;
        g = it->second;
        sw = screen_w_; sh = screen_h_;
        off = offset_of(it->second);
    }
    const int hx = p.has_host ? p.host_x : g.x + off.first;
    const int hy = p.has_host ? p.host_y : g.y + off.second;
    auto current = [&](GuestWin& out) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = wins_.find(p.wid);
        if (it == wins_.end()) return false;
        out = it->second;
        return true;
    };
    const std::string down = "E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}";
    const std::string up = "E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}";
    constexpr int kSteps = 8;
    // Only the edges, 1 pt inside (as on_resize_drag). The title bar is no use: in apps with a
    // unified toolbar its middle is a search field or buttons (Music: the press went into its
    // search field and the window never moved), and Tahoe's rounded corners lie outside the
    // resize band (a corner press dragged the whole window).
    auto edge_drag = [&](int sx, int sy, int ex, int ey) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            resize_window_ = kIdBase | p.wid;   // live frames while it grows (capture_loop)
        }
        // The pointer rests on the edge before the press: a press sent right after a jump
        // landed where the previous drag had ended (the left edge was dragged twice, down to
        // the app's minimum size), and macOS picks the resize cursor on hover.
        queue_abs(sx + (sx > ex ? 1 : sx < ex ? -1 : 0), sy + (sy > ey ? 1 : sy < ey ? -1 : 0));
        Sleep(80);
        queue_abs(sx, sy);
        Sleep(60);
        queue_events(down);
        Sleep(30);
        for (int s = 1; s <= kSteps; ++s) {
            Sleep(16);
            queue_abs(sx + (ex - sx) * s / kSteps, sy + (ey - sy) * s / kSteps);
        }
        Sleep(60);
        queue_events(up);
        Sleep(60);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (resize_window_ == (kIdBase | p.wid)) resize_window_ = 0;
        }
    };
    {
        // The Windows window keeps its origin while the Mac window changes under it.
        std::lock_guard<std::mutex> lk(mu_);
        offsets_.set(g.wid, g.pid, {hx - p.x, hy - p.y}, own_offset(g));
    }
    // A frame on the canvas display is not limited by display 0's size (the canvas clamped it to its own area).
    const bool on_canvas = canvas_ && canvas_->on_canvas_display({p.x, p.y, p.w, p.h});
    const int tr = on_canvas ? p.x + p.w : std::min(p.x + p.w, sw), tb = on_canvas ? p.y + p.h : std::min(p.y + p.h, sh);
    // A point of the edge no other window covers (a press there would go to that window),
    // from the middle outwards, away from the rounded corners. x or y fixed (the other -1).
    auto free_on_edge = [&](int fx, int fy, int from, int to) -> std::optional<int> {
        std::vector<FocusBounds> stack;
        int z = g.z;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid) stack.push_back({w.x, w.y, w.w, w.h, w.z});
            if (auto it = wins_.find(p.wid); it != wins_.end()) z = it->second.z;
        }
        const int mid = (from + to) / 2, reach = (to - from) / 2 - 30;
        for (int d = 0; d <= reach; d += 12)
            for (int c : {mid - d, mid + d}) {
                const int x = fx >= 0 ? fx : c, y = fy >= 0 ? fy : c;
                if (x >= 0 && y >= 0 && x < sw && y < sh && !guest_point_covered(x, y, z, stack)) return c;
            }
        return std::nullopt;
    };
    // Closed loop (window_sync.hpp): drag one edge, wait until the window has stopped moving, measure
    // it again and plan the next drag from what is really there. The old one-shot sequence trusted
    // its first reading: one stolen press, an animation or a half-finished drag left the window at
    // a size nobody asked for (green button: black bars; restore: a 220 pt tall Safari).
    // An edge that stops moving is at the app's minimum/maximum (or the screen's edge): not retried.
    auto settle = [&](GuestWin& out) {
        GuestWin prev{};
        int stable = 0;
        for (int i = 0; i < 30; ++i) {
            Sleep(60);
            GuestWin c;
            if (!current(c)) return false;
            stable = (i > 0 && c.x == prev.x && c.y == prev.y && c.w == prev.w && c.h == prev.h) ? stable + 1 : 0;
            prev = c;
            if (stable >= 2) break;
        }
        out = prev;
        return true;
    };
    const sync::Rect target{p.x, p.y, tr - p.x, tb - p.y};
    // Wherever macOS let it go (minimum sizes, the screen's edge): the Windows window keeps its
    // origin and takes the size the app really has.
    auto finish = [&] {
        last_press_ms_ = now_ms();   // fast frames while the app redraws
        std::lock_guard<std::mutex> lk(mu_);
        auto it = wins_.find(p.wid);
        if (it == wins_.end()) return;
        offsets_.set(it->second.wid, it->second.pid, {hx - it->second.x, hy - it->second.y}, own_offset(it->second));
        it->second.last_hash = 0;
        sync_host_window(it->second);
    };
    if (winshot_ && winshot_->ax() && target.w > 0 && target.h > 0) {
        WinshotClient::Placed got;
        std::string why;
        const int64_t t0 = now_ms();
        const bool ok = winshot_->place(p.wid, target.x, target.y, target.w, target.h, got, &why);
        {
            wsm::core::LogTo log(root_, "window-stream.log");
            log << "place " << p.wid << ": want " << target.x << "," << target.y << " " << target.w << "x" << target.h;
            if (ok) log << ", got " << got.x << "," << got.y << " " << got.w << "x" << got.h << " via accessibility in " << (now_ms() - t0) << " ms";
            else log << ": accessibility failed (" << why << "), dragging the edges";
            log << "\n";
        }
        if (ok) {
            {
                // The window list confirms it on its next report; until then the frame is known.
                std::lock_guard<std::mutex> lk(mu_);
                if (auto it = wins_.find(p.wid); it != wins_.end()) {
                    it->second.x = got.x; it->second.y = got.y; it->second.w = got.w; it->second.h = got.h;
                }
            }
            finish();
            return;
        }
    }
    sync::EdgePlanner planner(target, 2, 12);
    for (;;) {
        if (!settle(g)) return;
        const auto move = planner.next({g.x, g.y, g.w, g.h});
        if (!move) break;
        std::optional<int> along;
        switch (move->edge) {
            case sync::Edge::Left:
                if ((along = free_on_edge(g.x, -1, g.y, g.y + g.h))) edge_drag(g.x, *along, move->to, *along);
                break;
            case sync::Edge::Top:
                if ((along = free_on_edge(-1, g.y, g.x, g.x + g.w))) edge_drag(*along, g.y, *along, move->to);
                break;
            case sync::Edge::Right:
                if ((along = free_on_edge(g.x + g.w - 1, -1, g.y, g.y + g.h))) edge_drag(g.x + g.w - 1, *along, move->to - 1, *along);
                break;
            case sync::Edge::Bottom:
                if ((along = free_on_edge(-1, g.y + g.h - 1, g.x, g.x + g.w))) edge_drag(*along, g.y + g.h - 1, *along, move->to - 1);
                break;
        }
    }
    {
        sync::SizeLimits learned;
        planner.learn_limits({g.x, g.y, g.w, g.h}, learned);
        wsm::core::LogTo(root_, "window-stream.log")
            << "place " << p.wid << ": want " << target.x << "," << target.y << " " << target.w << "x" << target.h
            << ", got " << g.x << "," << g.y << " " << g.w << "x" << g.h << " after " << planner.rounds() << " drags"
            << (learned.any() ? " (app limit reached)" : "") << "\n";
    }
    finish();
}

// Caller holds mu_.
void WindowStreamer::leave_native_fullscreen() {
    // Per app: macOS shows a second full-screen window during the transition, and a second
    // Control+Command+F would put the app straight back.
    for (auto it = native_fs_.begin(); it != native_fs_.end();)
        it = now_ms() - it->second.first > 60000 ? native_fs_.erase(it) : std::next(it);
    for (const auto& [wid, g] : wins_) {
        if (wid == kMenuBarWid || g.layer != 0 || g.bundle.empty() || g.bundle == "com.apple.finder") continue;
        if (g.x != 0 || g.y != 0 || g.w < screen_w_ || g.h < screen_h_ || host_fullscreen_.count(wid)) continue;
        auto& [last, tries] = native_fs_[g.pid];
        if (tries >= 3 || now_ms() - last < 6000) continue;
        last = now_ms(); ++tries;
        const uint64_t id = kIdBase | wid;
        std::thread([this, id] {
            // Control+Command+F: the app is frontmost in its full-screen Space.
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"ctrl\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"f\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"f\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"ctrl\"}}}");
            // macOS animates out of the Space (~1 s); then the user still gets a fullscreen app,
            // WSM's own (the Mac window fills the screen, the Windows window the monitor).
            for (int i = 0; i < 40; ++i) {
                Sleep(100);
                GuestWin g;
                if (!lookup(id, g)) return;
                std::lock_guard<std::mutex> lk(mu_);
                if (g.x != 0 || g.y != 0 || g.w < screen_w_ || g.h < screen_h_) break;
                if (i == 39) return;
            }
            // Drags during the animation are ignored: wait until the frame has been still.
            GuestWin last;
            int64_t still_since = now_ms();
            for (int i = 0; i < 60 && now_ms() - still_since < 900; ++i) {
                Sleep(100);
                GuestWin g;
                if (!lookup(id, g)) return;
                if (g.x != last.x || g.y != last.y || g.w != last.w || g.h != last.h) { last = g; still_since = now_ms(); }
            }
            compositor_.set_fullscreen(id, true);
        }).detach();
    }
}

} // namespace wsm::runtime

namespace wsm::runtime {
// ===================================================================================================
// Full session (docs/full-session.md)
// ===================================================================================================

void WindowStreamer::set_full_session(bool on) {
    if (full_session_.exchange(on) == on) return;
    wsm::core::LogTo(root_, "window-stream.log") << "full session: rootless machinery " << (on ? "stopped" : "restored") << "\n";
    if (on) {
        if (auto wp = watch_proc_) TerminateProcess(static_cast<HANDLE>(wp), 0);     // the JXA window reporter
        if (winshot_) { winshot_->set_windows({}); winshot_->stop(); }              // no tunnel, no helper traffic
        apply_window_list(std::string());                                          // the rootless windows close properly: the console is no longer theirs
        compositor_.set_parked(true);                                              // nothing of them shows meanwhile
    } else {
        if (winshot_) winshot_->start();
        if (!desktop_active_.load()) compositor_.set_parked(false);
        watching_.store(false);                                                    // the watch loop re-detects the session, runs trim, prewarm, share
        setup_detection_known_.store(false);
        kick();
    }
}

} // namespace wsm::runtime
