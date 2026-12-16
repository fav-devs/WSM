// Mock wsmd: answers the daemon API (/api/*) with canned scenarios, so the WinUI Manager can be looked at page by page
// without a macOS runtime. Development only: nothing here ships. The Manager always talks to 127.0.0.1:17421, so run it
// there while the real wsmd is stopped:
//   node tools/mock-wsmd/server.mjs 17421      then GET /mock?scenario=<name> to choose the state (list at /mock)
// scripts/smoke-winui.ps1 -Mock <scenario> does both. Response shapes follow src/wsm-runtime/src/wsmd.cpp.
import http from "node:http";

const PORT = Number(process.argv[2] || process.env.PORT || 17500);

export const SCENARIOS = {
  "fresh":          "No runtime yet: the Manager shows the setup wizard.",
  "installing":     "Setup running. Add &p=35 to pin a percent, or &speed=30 to run faster than real time.",
  "setup-failed":   "Setup stopped with an error.",
  "setup-done":     "Setup finished (success screen).",
  "ready":          "Runtime ready, several apps, two open.",
  "ready-empty":    "Runtime ready, no apps yet.",
  "paused":         "Runtime resting.",
  "stopped":        "Runtime shut down.",
  "waking":         "Runtime starting.",
  "crashed":        "Runtime stopped unexpectedly.",
  "attention":      "macOS setup needs attention.",
  "app-installing": "Ready, with an app install in progress.",
  "desktop":        "Ready with the Mac desktop open on monitor 2.",
  "snapshots":      "Mac shut down, three restore points (two manual, one automatic) and one clone: the Snapshots page.",
  "snapshots-running": "Ready (macOS running) with restore points: actions offer to shut the Mac down first.",
  "snapshots-lowspace": "Shut down, one restore point, only 7 GB free: creating and cloning are blocked with the reason.",
  "session":        "Ready; the full macOS session card is on the Desktop page. Start walks the real states; &fail=1 ends in a failure; &signin=auto; &speed=N runs faster.",
  "no-desktop":     "Ready, daemon without /api/desktop (404).",
  "profiles":       "Ready, resource profiles on, macOS running lean: opening the Mac desktop asks to restart. &speed=N runs the restart faster.",
  "offline":        "Daemon unreachable: every API call fails.",
};

// Mirrors the real handlers: GET /api/desktop = window_streamer desktop_state_json() plus hotkey fields; POST fields that are
// left out reset to their defaults (desktop_api.hpp Request); the answer is {ok, state}.
const DESK = { active: false, monitors: 2, monitor: 0, scale: "fit", fullscreen: true, keys_captured: true, focused: true, modifiers: "windows",
  filter: "auto", source: "2560x1440", client: "3440x1440", frames_rendered: 0, uploads: 0, gpu: "NVIDIA GeForce RTX 3060", vnc: true, guest_resolution_changed: false };
const HK = { text: "Ctrl+Alt+M" };
const deskState = () => (DESK.active ? { ...DESK } : { ...DESK, monitor: 0, source: "0x0", client: "0x0", keys_captured: false, focused: false });
// Mac Files, Terminal, Developer tools, Clipboard (docs/feature-roadmap-ui.md). ?dev=full|clt|none picks the developer report, ?files=1 starts with the file provider running.
const MAC = { files: false, filesFail: false, dev: "full", devCheckedAt: 0, devRefreshing: 0, terminalVia: "wt", clipTo: -1, clipFrom: -1, installed: true };
const DEV_REPORTS = {
  full: { xcode: { installed: true, version: "15.4", build: "15F31d", path: "/Applications/Xcode.app/Contents/Developer" }, clt: { installed: true, version: "15.3.0.0.1.1708646388" },
    simulators: [{ name: "iPhone 15", runtime: "iOS 17.5", state: "Booted" }, { name: "iPhone 15 Pro", runtime: "iOS 17.5", state: "Shutdown" }, { name: "iPad Air (5th generation)", runtime: "iOS 17.5", state: "Shutdown" }],
    identities: [{ hash: "0123456789ABCDEF0123456789ABCDEF01234567", name: "Apple Development: Jane Doe (AB12CD34EF)" }] },
  clt: { xcode: { installed: false, version: "", build: "", path: "" }, clt: { installed: true, version: "15.3.0.0.1.1708646388" }, simulators: [], identities: [] },
  none: { xcode: { installed: false, version: "", build: "", path: "" }, clt: { installed: false, version: "" }, simulators: [], identities: [] },
};
const macUp = () => state() === "ready";
const MACSET = [
  { id: "notifications", kind: "toggle", title: "Mac notifications on Windows", detail: "Mac notifications show up as Windows notifications. wsm_notify needs Full Disk Access.", value: "on", choices: [] },
  { id: "notify-content", kind: "choice", title: "What notifications show", detail: "full: title and text. title: the title only. none: only the app's name.", value: "full", choices: ["full", "title", "none"] },
  { id: "links", kind: "toggle", title: "Open links on Windows", detail: "Web and mail links clicked on the Mac open on Windows (rules: link-rules.json). macOS asks once.", value: "off", choices: [] },
  { id: "apps", kind: "toggle", title: "Mac apps on the Windows taskbar", detail: "Running apps and Dock badges on Windows, clipboard pictures, dragging files out, screen control for agents.", value: "on", choices: [] },
  { id: "companion", kind: "toggle", title: "WSM Companion at login", detail: "The WSM menu in the Mac menu bar: Windows apps, windows and folders.", value: "on", choices: [] },
];
const MACSET_ACTIONS = [
  { id: "restart-helpers", title: "Restart WSM helpers", detail: "Restarts the helpers that are on." },
  { id: "doctor", title: "Check WSM", detail: "Checks the installed tools and says what is wrong." },
];
const filesJson = () => ({ running: MAC.files && macUp(), path: "C:\\Users\\you\\WSM-Mac", installed: MAC.installed, mac_running: macUp(), counters: MAC.files && macUp() ? { reads: 128, listings: 14 } : null });
const HOSTUSE = { mode: "balanced", bg: true };

const HKS = { desktop: "Ctrl+Alt+M", "show-hide": "Ctrl+Alt+H", launcher: "Ctrl+Alt+Space", "pause-resume": "Ctrl+Alt+P" };
const HKS_BUSY = new Set(["Ctrl+Alt+Space"]);   // pretend another program owns this one (shows the conflict message)
const deskGet = () => ({ ...deskState(), hotkey: HK.text, hotkey_status: HK.text ? "ok" : "off" });
const now = () => Date.now();
const MACAPPS = {
  protect: new Set(["com.apple.finder", "com.apple.dock"]),
  apps: [
    { bundle: "com.apple.Safari", name: "Safari", pid: 501, policy: "regular", hidden: false, active: true, mac_windows: 2, windows_on_host: 2, badge: "", icon: "" },
    { bundle: "com.apple.mail", name: "Mail", pid: 502, policy: "regular", hidden: false, active: false, mac_windows: 0, windows_on_host: 0, badge: "3", icon: "" },
    { bundle: "com.apple.finder", name: "Finder", pid: 300, policy: "regular", hidden: false, active: false, mac_windows: 0, windows_on_host: 0, badge: "", icon: "" },
    { bundle: "com.example.menubar", name: "Menu Bar Clock", pid: 503, policy: "accessory", hidden: false, active: false, mac_windows: 0, windows_on_host: 0, badge: "", icon: "" },
    { bundle: "com.example.sync", name: "Sync Helper", pid: 504, policy: "prohibited", hidden: false, active: false, mac_windows: 0, windows_on_host: 0, badge: "", icon: "" },
  ],
};
const COMPANION = { log: [
  { at: Date.now() - 65000, kind: "app", outcome: "allowed" },
  { at: Date.now() - 40000, kind: "file", outcome: "file type not allowed" },
  { at: Date.now() - 12000, kind: "url", outcome: "allowed" },
] };
const GUEST = { installed: "0.2.9", busy: 0, job: "", checked: Date.now() - 3600000, last: null };

const S = { second: { mode: "off", count: 1, main_monitor: 0, displays: [{ monitor: -1, width: 0, height: 0 }, { monitor: -1, width: 0, height: 0 }] }, notify: { enabled: false, respect_focus_assist: true, show_body: true, rate_per_minute: 20, rate_per_app_per_minute: 6, apps: [] }, links: { rules: [{ match: "github.com", target: "mac" }, { match: "*.corp.example", target: "windows" }], default: "windows", mac_to_windows: false, ask_first: [] }, scenario: "ready", started: now(), speed: 1, pin: null, plan: "", toggles: { auto: false, idle: false, update_auto: true, share: true },
  res: { cpus: 4, memory_mib: 5120 }, scale: "auto", password: "correct horse", failInstall: false, jobs: 0, appJob: null, update: { available: false, checking: false, checked_at: Math.floor(now() / 1000) - 7200 } };

// Resource profiles (GET /api/vm/profile, /api/settings/resource-profiles; POST /api/desktop may answer 409 restart_required / 202).
const PROF = { enabled: false, lean: { cpus: 3, memory_mib: 6144 }, desktop: { cpus: 5, memory_mib: 10240 }, active: { name: "lean", cpus: 3, memory_mib: 6144 },
  job: null, error: "" };
const HOST = { cpus: 16, memory_mib: 32768, min_cpus: 2, max_cpus: 15, min_memory_mib: 4096, max_memory_mib: 16384 };
const sameSize = (a, b) => a.cpus === b.cpus && a.memory_mib === b.memory_mib;
const profName = (s) => sameSize(s, PROF.desktop) ? "desktop" : sameSize(s, PROF.lean) ? "lean" : "custom";
const JOB_STEPS = [["shutting_down", 2], ["starting", 2], ["waiting_ready", 2], ["opening_desktop", 1]];     // seconds each, divided by speed
function profJobState() {
  if (!PROF.job) return PROF.error ? "failed" : "idle";
  const t = (now() - PROF.job.t0) / 1000 * S.speed;
  let acc = 0;
  for (const [name, d] of JOB_STEPS) { acc += d; if (t < acc) return name; }
  PROF.active = { name: "desktop", ...PROF.desktop }; DESK.active = true; PROF.job = null;                 // done
  return "idle";
}
function profStatus() {
  const st = profJobState();
  const running = ["ready", "profiles", "desktop"].includes(state());
  return { enabled: PROF.enabled, running, active: running ? { ...PROF.active, name: profName(PROF.active) } : null,
    next_start: { name: PROF.enabled ? "lean" : "custom", ...(PROF.enabled ? PROF.lean : S.res) },
    restart_pending: running && PROF.enabled && !sameSize(PROF.active, PROF.lean),
    desktop_needs_restart: PROF.enabled && running && !(PROF.active.cpus >= PROF.desktop.cpus && PROF.active.memory_mib >= PROF.desktop.memory_mib),
    profiles: { lean: PROF.lean, desktop: PROF.desktop }, host: HOST, transition: { state: st, error: PROF.error } };
}

const APPS = [
  ["com.apple.Safari", "Safari", "26.0", "#0a84ff"], ["com.apple.dt.Xcode", "Xcode", "26.1", "#1575f9"], ["com.apple.garageband10", "GarageBand", "10.4.12", "#f59f0b"],
  ["com.example.Pixelmator", "Pixelmator Pro", "3.6", "#d6336c"], ["com.example.Transmit", "Transmit", "5.10", "#2f9e44"], ["com.example.Nova", "Nova", "12.4", "#7048e8"],
];
const SYSTEM = ["Finder", "System Settings", "Console", "Disk Utility", "Messages", "FaceTime", "Terminal", "Activity Monitor"];
const SYSTEM_IDS = { Finder: "com.apple.finder", "System Settings": "com.apple.systempreferences", Console: "com.apple.Console", "Disk Utility": "com.apple.DiskUtility", Messages: "com.apple.MobileSMS", FaceTime: "com.apple.FaceTime", Terminal: "com.apple.Terminal", "Activity Monitor": "com.apple.ActivityMonitor" };

const state = () => S.scenario;
// Snapshots & backups (GET/POST /api/snapshots, GET /api/snapshots/space, GET /api/vms, POST /api/vm/clone|activate).
const GB = 1024 ** 3;
const SNAP = { seq: 4, points: [], settings: { max_auto: 3, reserve_gb: 8, auto_update: true, auto_repair: true, safety_before_restore: true }, job: { op: "", state: "idle", message: "", error: "", percent: -1 },
  vms: [], free: 25 * GB, timer: null };
function snapReset(sc) {
  const t = Math.floor(now() / 1000);
  SNAP.seq = 4; SNAP.job = { op: "", state: "idle", message: "", error: "", percent: -1 };
  SNAP.free = sc === "snapshots-lowspace" ? 7 * GB : 25 * GB;
  SNAP.points = sc === "snapshots-lowspace" ? [{ seq: 1, name: "Before Xcode 26", notes: "", kind: "manual", reason: "", created: t - 86400 * 3, disk_bytes: 46 * GB, grown_bytes: 1.2 * GB, in_image: true }] : [
    { seq: 3, name: "Before WSM update", notes: "", kind: "auto", reason: "update", created: t - 3600 * 5, disk_bytes: 48.1 * GB, grown_bytes: 0.4 * GB, in_image: true },
    { seq: 2, name: "Xcode installed and signed in", notes: "Command line tools, simulators for iOS 26 downloaded.", kind: "manual", reason: "", created: t - 86400 * 2, disk_bytes: 47.5 * GB, grown_bytes: 1.1 * GB, in_image: true },
    { seq: 1, name: "Fresh macOS", notes: "Right after setup.", kind: "manual", reason: "", created: t - 86400 * 9, disk_bytes: 21.3 * GB, grown_bytes: 26.8 * GB, in_image: true }];
  SNAP.vms = [{ dir: "wsm-default", label: "Original Mac", active: true, disk_bytes: 48.1 * GB, ssh_port: 2222, mac: "52:54:00:30:70:2c", created: 0, source: "" }];
  if (sc === "snapshots") SNAP.vms.push({ dir: "wsm-clone-xcode-beta", label: "Xcode beta", active: false, disk_bytes: 31.4 * GB, ssh_port: 2223, mac: "52:54:00:7e:11:90", created: t - 86400, source: "restore point 2" });
}
snapReset("snapshots");
function snapJob(op, ms, fn, shutdown) {
  SNAP.job = { op, state: "running", message: shutdown ? "Shutting the Mac down" : "Working", error: "", percent: op === "clone" ? 0 : -1 };
  if (shutdown) S.scenario = "stopped";
  const t0 = now();
  clearInterval(SNAP.timer);
  SNAP.timer = setInterval(() => {
    const f = Math.min(1, (now() - t0) / ms * S.speed);
    if (op === "clone") { SNAP.job.percent = Math.round(f * 100); SNAP.job.message = "Copying the Mac's disk"; }
    else SNAP.job.message = op === "restore" ? "Restoring" : op === "delete" ? "Deleting" : "Working";
    if (f >= 1) { clearInterval(SNAP.timer); fn(); SNAP.job = { ...SNAP.job, state: "done", message: "Done", percent: 100 }; }
  }, 200);
}
const snapRunning = () => READY_LIKE.includes(state());
const READY_LIKE = ["ready", "desktop", "no-desktop", "profiles", "session", "snapshots-running"];
const appList = () => state() === "ready-empty" || state() === "fresh" || state() === "installing" ? [] :
  [...APPS.map(([id, name, version]) => ({ id, name, version, min_macos: "13.0", bundle_path: "/Applications/" + name + ".app", executable_path: "", arch: name === "Nova" ? "arm64" : "x86_64", requires_arm64_translation: name === "Nova" })),
   ...SYSTEM.slice(0, 5).map((name) => ({ id: SYSTEM_IDS[name], name, version: "26.0", min_macos: "26.0", bundle_path: "/System/Applications/" + name + ".app", executable_path: "", arch: "x86_64", requires_arm64_translation: false }))];
const openWindows = () => (["ready", "desktop", "no-desktop", "profiles", "session", "app-installing", "snapshots-running"].includes(state()) ? [{ id: 1, pid: 410, title: "Xcode", width: 1280, height: 800, frames: 9000 }, { id: 2, pid: 512, title: "Safari", width: 1100, height: 760, frames: 4000 }] : []);

function setupProgress() {
  const sc = state();
  if (sc === "setup-done") return { state: "ready", percent: 100, title: "macOS is ready", detail: "", error: "", busy: false };
  if (sc === "setup-failed") return { state: "failed", percent: 58, title: "Installing macOS", detail: "", busy: false,
    error: "The macOS installer stopped at 58%: the virtual disk ran out of space on F:. Free about 12 GB on F: and try again." };
  if (sc !== "installing") return { state: sc === "fresh" ? "idle" : "ready", percent: sc === "fresh" ? 0 : 100, title: "", detail: "", error: "", busy: false };
  const mins = ((now() - S.started) / 60000) * S.speed;                  // simulated minutes since begin
  let p = S.pin != null ? S.pin : Math.min(99, Math.round(mins / 45 * 100));
  const set = (st, title, detail = "") => ({ state: st, percent: p, title, detail, error: "", busy: true });
  if (p < 3) return set("preparing", "Checking this PC");
  if (p < 40) return set("downloading", "Downloading macOS from Apple", `${(p / 40 * 13.1).toFixed(1)} of 13.1 GB`);
  if (p < 46) return set("booting", "Starting the macOS installer");
  if (p < 58) return set("copying", "Copying the installer", "This takes a few minutes");
  if (p < 93) return set("installing", "Installing macOS", "Your PC can be used normally meanwhile");
  if (p < 97) return set("first_boot", "Setting up macOS for WSM", "Account, sign-in and remote access");
  return set("finishing", "Finishing up");
}
const vmStatus = () => {
  const sc = state();
  const map = { ready: "ready", session: "ready", "snapshots-running": "ready", snapshots: "stopped", "snapshots-lowspace": "stopped", profiles: "ready", desktop: "ready", "no-desktop": "ready", "ready-empty": "ready", "app-installing": "ready", paused: "paused", stopped: "stopped", waking: "booting", crashed: "crashed", attention: "setup_attention", installing: "stopped", fresh: "stopped" };
  const st = map[sc] || "stopped";
  const live = ["ready", "booting", "setup_attention"].includes(st);
  return { state: st, working_set_mb: st === "ready" ? 3180 : st === "paused" ? 2650 : 0, pid: live ? 4120 : 0, uptime_ms: live ? 1000 * 60 * 94 + 12000 : 0, guest_connected: live,
    open_windows: openWindows().length, last_error: sc === "crashed" ? "qemu exited with code 3" : "", vcpus: PROF.enabled ? PROF.active.cpus : S.res.cpus, ram_mb: PROF.enabled ? PROF.active.memory_mib : S.res.memory_mib, headless: true, compositor_gpu: "NVIDIA GeForce RTX 3060" };
};
const plan = () => {
  const base = { reuse_installer: false, whpx_ready: true, whpx_problem: "", emulated: false, macos_name: "macOS Tahoe 26", download_bytes: 13100000000,
    disk_needed_bytes: 40000000000, free_bytes: 412000000000, drive: "F:", drive_kind: "nvme", fast_drive: "", fast_drive_kind: "", fast_drive_free: 0, storage_path: "F:\\WSM\\runtime", minutes: 45 };
  if (S.plan.includes("hdd")) Object.assign(base, { drive_kind: "hdd", minutes: 90, fast_drive: "D:", fast_drive_kind: "nvme", fast_drive_free: 220000000000 });
  if (S.plan.includes("lowspace")) Object.assign(base, { free_bytes: 18400000000 });
  if (S.plan.includes("whpx")) Object.assign(base, { whpx_ready: false, whpx_problem: "Windows Hypervisor Platform is turned off. Turn it on in Windows Features, then restart Windows." });
  if (S.plan.includes("arm")) Object.assign(base, { emulated: true, minutes: 300 });
  if (S.plan.includes("reuse")) Object.assign(base, { reuse_installer: true, minutes: 30, download_bytes: 0 });
  return base;
};
function installStatus() {
  if (!S.appJob) return { job: S.jobs, running: false, done: false, ok: false, percent: 0, stage: "", error: "", file: "", opens: true, apps: [] };
  const j = S.appJob; const t = (now() - j.t0) / 1000 * S.speed; const percent = Math.min(100, Math.round(t * 10));
  if (state() === "app-installing" && j.pinned) return { job: j.id, running: true, done: false, ok: false, percent: 46, stage: "Copying into macOS", error: "", file: j.file, opens: true, apps: [] };
  if (percent >= 100) { S.appJob = null; return { job: j.id, running: false, done: true, ok: true, percent: 100, stage: "Done", error: "", file: j.file, opens: true, apps: [{ id: "com.example.New", name: j.file.replace(/\.\w+$/, "") }] }; }
  return { job: j.id, running: true, done: false, ok: false, percent, stage: percent < 40 ? "Mounting the disk image" : "Copying into macOS", error: "", file: j.file, opens: true, apps: [] };
}
// Full session mock: start walks through the real states over ~6 s (x speed); stop back to off over ~3 s.
const SESS = { t0: 0, stopT0: 0, passwordSaved: false, desktopOpen: false, shortcut: true, fail: false,
  settings: { account: "wsmfull", sign_in: "login_window", admin: false, force_logout: false, match_windows_region: true, set_time_zone: false, desktop_profile: true } };
function sessState() {
  if (SESS.stopT0) { const t = (now() - SESS.stopT0) / 1000 * S.speed; if (t > 3) { SESS.stopT0 = 0; SESS.t0 = 0; SESS.desktopOpen = false; return "off"; } return t < 1.5 ? "stopping" : "returning_rootless"; }
  if (!SESS.t0) return "off";
  const t = (now() - SESS.t0) / 1000 * S.speed;
  if (SESS.fail && t > 3) return "failed";
  const order = [[1, "starting_vm"], [2.5, "preparing_account"], [4, "leaving_rootless"], [5.5, "login_screen"], [7, "signing_in"]];
  for (const [lim, name] of order) if (t < lim) { if (name === "signing_in" && SESS.settings.sign_in !== "auto") return "login_screen"; return name; }
  return SESS.settings.sign_in === "auto" ? "active" : "login_screen";            // login window mode: the person signs in by hand
}
function sessStatus() {
  const st = sessState();
  return { state: st, active: st === "active", busy: !["off", "active", "failed", "login_screen"].includes(st), rootless_suspended: !["off", "starting_vm", "preparing_account", "failed"].includes(st),
    password_saved: SESS.passwordSaved, note: "", error: st === "failed" ? "A Mac app in the app-window session did not quit (it may be asking to save). Save or close it, or turn on \"Force the app-window session to log out\" in the full-session settings." : "",
    settings: SESS.settings, desktop_open: SESS.desktopOpen && st !== "off", vm_running: true, shortcut: SESS.shortcut };
}
const json = (res, obj, code = 200) => { res.writeHead(code, { "Content-Type": "application/json", "Cache-Control": "no-store" }); res.end(JSON.stringify(obj)); };

const ICON_SVG = (c, l) => `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><rect x="4" y="4" width="56" height="56" rx="13" fill="${c}"/><text x="32" y="42" text-anchor="middle" font-family="Segoe UI,Arial" font-size="28" font-weight="700" fill="#fff">${l}</text></svg>`;

// ---- Settings > Network (shapes follow src/wsm-runtime/src/network_service.cpp; rules mirror net_config.hpp)
// This PC's adapters as on the owner's machine: Wi-Fi up, Ethernet unplugged, the rest virtual.
const NET_ADAPTERS = [
  { id: "{8A3F-WIFI}", name: "Wi-Fi", description: "Intel(R) Dual Band Wireless-AC 8260", kind: "wifi", bridge: "macnat", up: true, ipv4: "10.0.0.205", gateway: "10.0.0.1", mac: "a4:34:d9:00:11:22",
    note: "Wi-Fi can't carry a second MAC address. WSM shares this PC's address for the Mac (IPv4 only); it usually works, but some routers and access points with client isolation won't pass it." },
  { id: "{5C21-ETH2}", name: "Ethernet 2", description: "Intel(R) Ethernet Connection (7) I219-V", kind: "ethernet", bridge: "transparent", up: false, ipv4: "", gateway: "", mac: "d8:cb:8a:00:33:44", note: "Not connected right now. Plug in the cable first." },
  { id: "{77D0-HV}", name: "vEthernet (Default Switch)", description: "Hyper-V Virtual Ethernet Adapter", kind: "virtual", bridge: "no", up: true, ipv4: "172.18.160.1", gateway: "", mac: "00:15:5d:00:00:01", note: "A virtual adapter (Hyper-V, VPN, Bluetooth, VM host-only...). It isn't connected to your real network." },
  { id: "{12AB-VBOX}", name: "Ethernet 3", description: "VirtualBox Host-Only Ethernet Adapter", kind: "virtual", bridge: "no", up: true, ipv4: "192.168.56.1", gateway: "", mac: "0a:00:27:00:00:0a", note: "A virtual adapter (Hyper-V, VPN, Bluetooth, VM host-only...). It isn't connected to your real network." },
  { id: "{9E00-TS}", name: "Tailscale", description: "Tailscale Tunnel", kind: "tunnel", bridge: "no", up: true, ipv4: "100.106.47.41", gateway: "", mac: "00:00:00:00:00:00", note: "A VPN or tunnel carries IP packets only, not Ethernet frames." },
];
const NET = { mode: "nat", adapter: "", applied: "nat", npcap: false, forwards: [], testFail: false };
const netRunning = () => ["ready", "desktop", "no-desktop", "profiles", "app-installing", "paused"].includes(state());
const netEffective = () => NET.mode === "bridged" && NET.npcap && NET_ADAPTERS.find((a) => a.id === NET.adapter && a.bridge !== "no") ? "bridged" : "nat";
const netProblem = () => NET.mode !== "bridged" ? "" : !NET.adapter ? "Pick the PC network adapter the Mac should share." : !NET.npcap ? "Bridging needs Npcap (a free, signed packet-capture driver). Run the one-time setup script from Settings > Network, then restart the Mac." : "";
const netStatus = () => {
  const run = netRunning(), br = NET.applied === "bridged" && run;
  const guest = run ? { nat: { ip: "10.0.2.15", mac: "52:54:00:30:70:2c", up: true }, lan: br ? { ip: "10.0.0.231", mac: "52:54:00:30:70:2d", up: true } : { ip: "", mac: "", up: false },
    gateway: br ? "10.0.0.1" : "10.0.2.2", gateway_if: br ? "en1" : "en0", dns: br ? "10.0.0.1" : "10.0.2.3", hostname: "wsm-mac" } : null;
  return { ok: true, mode: NET.mode, effective: netEffective(), applied: run ? NET.applied : "", restart_pending: run && NET.applied !== netEffective(), running: run, npcap: NET.npcap, problem: netProblem(),
    adapter: NET.adapter, ssh_port: 2222, nat_mac: "52:54:00:30:70:2c", lan_mac: "52:54:00:30:70:2d", adapters: NET_ADAPTERS, forwards: NET.forwards,
    bridge: br ? { running: true, guest_ip: "10.0.0.231", mode: "macnat", to_wire: 1842, to_guest: 2310, dropped_wire: 12, dropped_guest: 905 } : { running: false }, guest };
};
function netApi(p, m, body, res) {
  let b = {}; try { b = JSON.parse(body); } catch {}
  const bad = (error) => json(res, { ok: false, error }, 400);
  if (p === "/api/net/status") return json(res, netStatus());
  if (p === "/api/net/mode") {
    if (!["nat", "bridged"].includes(b.mode)) return bad("Unknown mode.");
    if (b.mode === "bridged") {
      const a = NET_ADAPTERS.find((x) => x.id === (b.adapter || NET.adapter));
      if (!(b.adapter || NET.adapter)) return bad("Pick the PC network adapter the Mac should share.");
      if (!a) return bad("That adapter isn't on this PC any more. Pick another one.");
      if (a.bridge === "no") return bad("That adapter can't carry the Mac's traffic. Pick your Ethernet or Wi-Fi adapter.");
      NET.adapter = a.id;
    }
    NET.mode = b.mode; return json(res, netStatus());
  }
  if (p === "/api/net/forward") {
    const f = { proto: b.proto || "tcp", bind: b.bind || "127.0.0.1", host: Number(b.host), guest: Number(b.guest), label: b.label || "" };
    if (!(f.host >= 1 && f.host <= 65535 && f.guest >= 1 && f.guest <= 65535)) return bad("The PC port must be between 1 and 65535.");
    if ([2222, 17421, 17422, 15915, 4445].includes(f.host)) return bad("That PC port is used by WSM itself. Pick another one.");
    if (NET.forwards.some((e) => e.proto === f.proto && e.host === f.host && (e.bind === f.bind || e.bind === "0.0.0.0" || f.bind === "0.0.0.0"))) return bad("A forward from that PC port already exists.");
    NET.forwards.push(f); return json(res, netStatus());
  }
  if (p === "/api/net/forward/remove") {
    const i = NET.forwards.findIndex((e) => e.proto === (b.proto || "tcp") && e.host === Number(b.host));
    if (i < 0) return bad("No such forward."); NET.forwards.splice(i, 1); return json(res, netStatus());
  }
  if (p === "/api/net/test") {
    if (!netRunning()) return json(res, { ok: false, error: "The Mac isn't running. Start it first." });
    const f = NET.testFail;
    return json(res, { ok: true, gateway: "10.0.2.2", mode: NET.applied, lan_ip: NET.applied === "bridged" ? "10.0.0.231" : "", checks: [
      { id: "gateway", label: "Reach the router", ok: true }, { id: "internet", label: "Reach the internet (1.1.1.1)", ok: !f }, { id: "dns", label: "Look up a name (example.com)", ok: !f }, { id: "http", label: "Open a web page (HTTPS)", ok: !f, detail: f ? "000" : "200" } ] });
  }
  return json(res, { error: "not_found" }, 404);
}

function api(req, res, url, body) {
  const p = url.pathname, m = req.method;
  if (state() === "offline") { req.socket.destroy(); return; }
  if (p === "/api/icons-mock") return json(res, {});
  if (p === "/api/apps/icon") {                                  // SVG stand-in for the daemon's PNG
    const id = url.searchParams.get("id") || ""; const a = APPS.find((x) => x[0] === id);
    if (!a && !id.startsWith("com.apple.")) { res.writeHead(404); return res.end(); }
    const name = a ? a[1] : Object.keys(SYSTEM_IDS).find((k) => SYSTEM_IDS[k] === id) || "?";
    res.writeHead(200, { "Content-Type": "image/svg+xml" }); return res.end(ICON_SVG(a ? a[3] : "#6b7280", name[0]));
  }
  if (p === "/api/desktop") {
    if (state() === "no-desktop") return json(res, { error: "not_found" }, 404);
    if (m === "POST") {
      let b = {}; try { b = JSON.parse(body); } catch { return json(res, { ok: false, error: "body must be a JSON object" }, 400); }
      const action = b.action || "open";
      if (!["open", "close", "toggle"].includes(action)) return json(res, { ok: false, error: "action must be open, close or toggle" }, 400);
      if (b.scale !== undefined && !["fit", "fill", "integer", "native"].includes(b.scale)) return json(res, { ok: false, error: "scale must be fit, fill, integer or native" }, 400);
      const opening = action === "open" || (action === "toggle" && !DESK.active);
      if (PROF.enabled && opening && !(PROF.active.cpus >= PROF.desktop.cpus && PROF.active.memory_mib >= PROF.desktop.memory_mib)) {
        if (!b.restart_for_profile) return json(res, { ok: false, error: "restart_required", profile: "desktop", from: { ...PROF.active, name: profName(PROF.active) }, to: { name: "desktop", ...PROF.desktop }, message: "Restart macOS with more resources?" }, 409);
        PROF.job = { t0: now() }; PROF.error = "";
        return json(res, { ok: true, restarting: true, profile: "desktop", to: { name: "desktop", ...PROF.desktop } }, 202);
      }
      if (b.filter !== undefined && !["auto", "nearest", "bilinear", "bicubic", "lanczos"].includes(b.filter)) return json(res, { ok: false, error: "filter must be auto, nearest, bilinear, bicubic or lanczos" }, 400);
      if (action === "close" || (action === "toggle" && DESK.active)) DESK.active = false;
      else { DESK.active = true; DESK.scale = b.scale || "fit"; DESK.fullscreen = b.borderless !== false; DESK.modifiers = b.modifiers || "windows"; DESK.monitor = b.monitor == null ? 0 : b.monitor; DESK.keys_captured = b.capture_keys !== false; DESK.filter = b.filter || "auto"; }
      return json(res, { ok: true, state: deskState() });
    }
    return json(res, deskGet());
  }
  if (p === "/api/settings/desktop-hotkey") {
    if (m === "POST") { const v = body.trim(); if (v && !/^((ctrl|alt|shift|win)\+)+[a-z0-9]$|^((ctrl|alt|shift|win)\+)+f\d+$/i.test(v)) return json(res, { ok: false, error: "not a hotkey (use for example Ctrl+Alt+M)" }, 400); HK.text = v; return json(res, { ok: true }); }
    return json(res, { hotkey: HK.text, status: HK.text ? "ok" : "off" });
  }
  if (p === "/api/files/status") return json(res, filesJson());
  if (p === "/api/files/open") return json(res, { ok: true });
  if (p === "/api/files/start") { if (!macUp()) return json(res, { ok: false, error: "macOS isn't running. Start it first; WSM does not start it for this." }, 409); MAC.files = true; return json(res, filesJson()); }
  if (p === "/api/files/stop") { MAC.files = false; return json(res, filesJson()); }
  if (p === "/api/terminal/open") return json(res, { ok: true, via: MAC.terminalVia });
  // Running Mac apps (wsm/mac_apps_model.hpp), WSM Companion (companion_model.hpp), guest payload (guest_bundle.cpp).
  if (p === "/api/mac/apps" && m === "GET") {
    if (!macUp()) return json(res, { known: false, updated_ms: 0, apps: [] });
    return json(res, { known: true, updated_ms: now(), apps: MACAPPS.apps.map((a) => ({ ...a, can_quit: !MACAPPS.protect.has(a.bundle) })) });
  }
  { const mv = p.match(/^\/api\/mac\/apps\/(activate|hide|quit|sync)$/);
    if (mv) {
      if (m !== "POST") return json(res, { ok: false, error: "method" }, 405);
      if (!macUp()) return json(res, { ok: false, error: "mac not connected" }, 503);
      if (mv[1] === "sync") return json(res, { ok: true });
      let b = ""; try { b = JSON.parse(body).bundle || ""; } catch { return json(res, { ok: false, error: "bad json" }, 400); }
      if (mv[1] === "quit" && MACAPPS.protect.has(b)) return json(res, { ok: false, error: "protected" }, 400);
      const a = MACAPPS.apps.find((x) => x.bundle === b);
      if (!a && mv[1] !== "activate") return json(res, { ok: false, error: "not running" }, 404);
      if (a && mv[1] === "hide") a.hidden = true;
      if (a && mv[1] === "activate") { MACAPPS.apps.forEach((x) => (x.active = false)); a.active = true; a.hidden = false; }
      if (a && mv[1] === "quit") MACAPPS.apps = MACAPPS.apps.filter((x) => x !== a);
      return json(res, { ok: true });
    }
  }
  if (p === "/api/companion/log") return json(res, { now_ms: Date.now(), log: COMPANION.log });
  if (p === "/api/companion/push") { if (m !== "POST") return json(res, { ok: false }, 405); return json(res, { ok: macUp() }, macUp() ? 200 : 503); }
  if (p === "/api/companion/snapshot") return json(res, { v: 1, host: { name: "DESKTOP-WSM" }, apps: [], windows: [], folders: {} });
  // Mac > Settings (docs/wsm-menu.md): what `wsmg settings --json` would say, through wsmd's checks.
  if (p === "/api/guest/settings") {
    if (m !== "GET" && m !== "POST") return json(res, { ok: false, error: "GET or POST" }, 405);
    if (!macUp()) return json(res, { ok: false, error: "macOS is not running" }, 409);
    if (!GUEST.installed) return json(res, { ok: false, error: "WSM's tools are not installed on the Mac yet (the guest payload installs them when macOS connects)" }, 409);
    let output;
    if (m === "POST") {
      let b = {}; try { b = JSON.parse(body); } catch { return json(res, { ok: false, error: "the body must be a JSON object" }, 400); }
      if (b.action) {
        if (!MACSET_ACTIONS.some(a => a.id === b.action)) return json(res, { ok: false, error: `settings: unknown action '${b.action}'` }, 400);
        output = b.action === "doctor"
          ? "ok   version      0.3.0\nok   manifest\nok   payload hashes\nok   ~/bin/wsmg\nwarn agents        notify is off\nok   signatures"
          : "restarted: apps companion";
      } else {
        const s = MACSET.find(x => x.id === b.id);
        if (!s) return json(res, { ok: false, error: `settings: unknown setting '${b.id}'` }, 400);
        if (s.value === "unavailable") return json(res, { ok: false, error: `settings: ${b.id} is not available in this build` }, 409);
        const ok = s.kind === "choice" ? s.choices.includes(b.value) : b.value === "on" || b.value === "off";
        if (!ok) return json(res, { ok: false, error: `settings: ${b.id} takes ${s.kind === "choice" ? s.choices.join(", ") : "on or off"}` }, 400);
        s.value = b.value; output = "";
      }
    }
    return json(res, { ok: true, ...(output !== undefined ? { output } : {}), settings: MACSET, actions: MACSET_ACTIONS });
  }
  if (p === "/api/guest/status") {
    if (GUEST.busy && now() - GUEST.busy > 2500) { GUEST.busy = 0; GUEST.checked = Date.now(); if (GUEST.job !== "check") { GUEST.installed = "0.3.0"; GUEST.last = { ran: true, exit_code: 0, message: "installed wsm-guest 0.3.0" }; } }
    const reachable = macUp(), same = GUEST.installed === "0.3.0";
    const action = !reachable ? "guest_unreachable" : !GUEST.installed || !same ? "install" : "none";
    return json(res, { host_version: "0.2.6", bundle: { version: "0.3.0", content_id: "c0ffee", min_host_version: "0.2.6" },
      guest: reachable ? (GUEST.installed ? { reachable: true, installed: true, version: GUEST.installed, content_id: same ? "c0ffee" : "beef", previous: same ? "0.2.9" : null, built: true, agents: ["apps", "notify"] } : { reachable: true, installed: false }) : { reachable: false, installed: false },
      action: GUEST.checked ? action : "unknown", reason: GUEST.checked ? "" : "not checked yet", last: GUEST.last, busy: !!GUEST.busy, checked_ms: GUEST.checked });
  }
  if (p === "/api/guest/check" || p === "/api/guest/update") {
    if (m !== "POST") return json(res, { ok: false, error: "method" }, 405);
    if (GUEST.busy) return json(res, { ok: false, error: "busy" }, 409);
    GUEST.busy = now(); GUEST.job = p.endsWith("check") ? "check" : "update";
    return json(res, { ok: true }, 202);
  }
  if (p === "/api/dev/status") {
    const up = macUp(); if (MAC.devRefreshing && now() - MAC.devRefreshing > 1200) { MAC.devRefreshing = 0; MAC.devCheckedAt = now(); }
    if (up && !MAC.devCheckedAt && !MAC.devRefreshing) MAC.devRefreshing = now();
    const out = { mac: up ? "running" : "off", refreshing: !!MAC.devRefreshing, checked_ms_ago: MAC.devCheckedAt ? now() - MAC.devCheckedAt : -1 };
    if (MAC.devCheckedAt && DEV_REPORTS[MAC.dev]) out.report = DEV_REPORTS[MAC.dev];
    return json(res, out);
  }
  if (p === "/api/dev/refresh") { if (!macUp()) return json(res, { ok: false, error: "Mac is off" }, 409); MAC.devRefreshing = now(); return json(res, { ok: true }, 202); }
  if (p === "/api/clipboard") { const t = now(); return json(res, { shared: true, mac: macUp() ? "running" : "off", to_mac_ms_ago: MAC.clipTo < 0 ? -1 : t - MAC.clipTo, from_mac_ms_ago: MAC.clipFrom < 0 ? -1 : t - MAC.clipFrom }); }
  if (p === "/api/settings/audio-input") { if (m === "POST") HOSTUSE.mic = body.trim() === "on"; return json(res, { enabled: !!HOSTUSE.mic, windows_consent: "allowed", applies: "next macOS start" }); }

  if (p === "/api/settings/native-resample") { if (m === "POST") HOSTUSE.native = body.trim() === "on"; return json(res, { enabled: !!HOSTUSE.native }); }

  if (p === "/api/settings/iconic-thumbnails") { if (m === "POST") HOSTUSE.iconic = body.trim() === "on"; return json(res, { enabled: !!HOSTUSE.iconic }); }

  if (p === "/api/settings/host-usage") {
    if (m === "POST") { const v = body.trim().toLowerCase(); if (!["balanced", "low", "unlimited"].includes(v)) return json(res, { ok: false, error: "mode must be balanced, low or unlimited" }, 400); HOSTUSE.mode = v; }
    const bg = HOSTUSE.mode !== "unlimited" && state() === "ready" && HOSTUSE.bg;
    const cap = HOSTUSE.mode === "low" ? (bg ? 25 : 50) : HOSTUSE.mode === "balanced" && bg ? 60 : 0;
    return json(res, { mode: HOSTUSE.mode, background: bg, attached: state() === "ready", cpu_cap_supported: true, cap_pct_of_vcpus: cap, priority: cap ? "below_normal" : "normal", eco_qos: bg, qemu_cpu_cores: 0.4, vcpus: 4, host_logical: 16 });
  }
  if (p === "/api/settings/hotkeys") {
    const labels = { desktop: "Mac Desktop", "show-hide": "Show or hide all Mac windows", launcher: "Quick launcher", "pause-resume": "Pause or resume macOS" };
    const defs = { desktop: "Ctrl+Alt+M", "show-hide": "Ctrl+Alt+H", launcher: "Ctrl+Alt+Space", "pause-resume": "Ctrl+Alt+P" };
    HKS.desktop = HK.text;
    const view = () => {
      const keys = Object.keys(defs), conflicts = [];
      for (let i = 0; i < keys.length; i++) for (let j = i + 1; j < keys.length; j++) if (HKS[keys[i]] && HKS[keys[i]] === HKS[keys[j]]) conflicts.push({ a: keys[i], b: keys[j], chord: HKS[keys[i]] });
      return { hotkeys: keys.map((k) => ({ action: k, label: labels[k], chord: HKS[k], default: defs[k], status: !HKS[k] ? "off" : HKS_BUSY.has(HKS[k]) ? "another program already uses " + HKS[k] : "ok" })), conflicts };
    };
    if (m === "POST") {
      let b; try { b = JSON.parse(body); } catch { b = {}; }
      if (!(b.action in defs)) return json(res, { ok: false, error: "unknown action" }, 400);
      let c = b.chord === "default" ? defs[b.action] : (b.chord || "");
      if (c) {
        const parts = c.replace(/\s/g, "").split("+"), key = parts.pop();
        if (!parts.length || !parts.every((x) => /^(ctrl|alt|shift|win)$/i.test(x)) || !/^([a-z0-9]|f\d{1,2}|space|enter|tab|up|down|left|right)$/i.test(key)) return json(res, { ok: false, error: "not a hotkey (use for example Ctrl+Alt+H)" }, 409);
        const order = ["Ctrl", "Alt", "Shift", "Win"], mods = order.filter((o) => parts.some((x) => x.toLowerCase() === o.toLowerCase()));
        c = [...mods, key.length === 1 ? key.toUpperCase() : key[0].toUpperCase() + key.slice(1).toLowerCase()].join("+").replace(/\+F(\d+)$/i, "+F$1");
        const other = Object.keys(defs).find((k) => k !== b.action && HKS[k] === c);
        if (other) return json(res, { ok: false, error: `${c} is already used by ${labels[other]}` }, 409);
      }
      HKS[b.action] = c; if (b.action === "desktop") HK.text = c;
    }
    return json(res, view());
  }
  if (p === "/api/share") { if (m === "POST") { S.toggles.share = body.includes("on"); return json(res, { ok: true, enabled: S.toggles.share }); } return json(res, { enabled: S.toggles.share, mac_path: "~/Windows" }); }
  if (p === "/api/system") return json(res, { cpu_name: "AMD Ryzen 7 5800X", logical_cpus: 16, total_ram_mb: 32768, avail_ram_mb: state() === "ready" ? 17400 : 24000, gpu: "NVIDIA GeForce RTX 3060", storage_free_gb: 412 });
  if (p === "/api/vm/profile" || p === "/api/settings/resource-profiles") {
    if (m === "POST" && p !== "/api/vm/profile") { let b = {}; try { b = JSON.parse(body); } catch {}
      if (typeof b.enabled === "boolean") PROF.enabled = b.enabled;
      for (const k of ["lean", "desktop"]) if (b[k]) {
        const s = { cpus: Math.min(HOST.max_cpus, Math.max(HOST.min_cpus, b[k].cpus)), memory_mib: Math.min(HOST.max_memory_mib, Math.max(HOST.min_memory_mib, Math.floor(b[k].memory_mib / 256) * 256)) };
        PROF[k] = s;
      }
      return json(res, { ok: true, adjusted: false, status: profStatus() });
    }
    return json(res, profStatus());
  }
  if (p === "/api/snapshots/space") {
    const disk = 48.1 * GB, reserve = SNAP.settings.reserve_gb * GB, can = SNAP.free >= reserve + 8 * 1024 * 1024, canClone = SNAP.free >= 40 * GB + reserve;
    return json(res, { ok: true, disk_file_bytes: disk, disk_virtual_bytes: 128 * GB, free_bytes: SNAP.free, reserve_bytes: reserve, sidecar_bytes: 6 * 1024 * 1024, clone_need_bytes: 40 * GB,
      points_estimate_bytes: SNAP.points.reduce((a, x) => a + x.grown_bytes, 0), can_create: can, can_clone: canClone,
      create_blocked_reason: can ? "" : `Only ${Math.round(SNAP.free / 1048576)} MB is free on this drive; at least ${Math.round((reserve + 8388608) / 1048576)} MB is needed so the Mac keeps room to grow. Delete a restore point or free up space.`,
      clone_blocked_reason: canClone ? "" : `A clone needs about ${Math.round(40 + SNAP.settings.reserve_gb)} GB free (the Mac's data plus a safety margin); ${Math.round(SNAP.free / GB)} GB is free.` });
  }
  if (p === "/api/snapshots" && m === "GET") return json(res, { ok: true, vm_running: snapRunning(), installed: true, journal_pending: false, error: "", settings: SNAP.settings, job: SNAP.job, points: SNAP.points });
  if (p === "/api/snapshots" && m === "POST") {
    let b = {}; try { b = JSON.parse(body); } catch {}
    const sd = !!b.shutdown_first;
    if (b.action === "settings") { for (const k of Object.keys(SNAP.settings)) if (b[k] !== undefined) SNAP.settings[k] = b[k]; return json(res, { ok: true, settings: SNAP.settings }); }
    if (b.action === "rename") { const x = SNAP.points.find((q) => q.seq === b.seq); if (x) { x.name = b.name || x.name; x.notes = b.notes || ""; } return json(res, { ok: true }); }
    if (snapRunning() && !sd) return json(res, { ok: false, error: "Shut the Mac down first: restore points and clones are made while it is off." }, 409);
    if (SNAP.job.state === "running") return json(res, { ok: false, error: "Another restore point operation is still running." }, 409);
    if (b.action === "create") { snapJob("create", 2500, () => SNAP.points.unshift({ seq: ++SNAP.seq, name: b.name || "Restore point", notes: b.notes || "", kind: "manual", reason: "", created: Math.floor(now() / 1000), disk_bytes: 48.1 * GB, grown_bytes: 0, in_image: true }), sd); }
    else if (b.action === "restore") { snapJob("restore", 4000, () => { if (SNAP.settings.safety_before_restore && !b.skip_safety) SNAP.points.unshift({ seq: ++SNAP.seq, name: "Before restore", notes: "Taken automatically before restoring an earlier restore point.", kind: "auto", reason: "restore", created: Math.floor(now() / 1000), disk_bytes: 48.1 * GB, grown_bytes: 0, in_image: true }); }, sd); }
    else if (b.action === "export") { if (!/^([A-Za-z]:[\\/]|\\\\)/.test(b.dest || "")) return json(res, { ok: false, error: "Enter the full path of a folder, for example E:\WSM backups." }, 400); snapJob("export", 4000, () => { SNAP.exports = (SNAP.exports || []).concat([{ seq: b.seq, dest: b.dest }]); }, sd); }
    else if (b.action === "import") { if (!b.dir) return json(res, { ok: false, error: "Enter the backup folder." }, 400); snapJob("import", 4000, () => SNAP.vms.push({ dir: "wsm-clone-imported", label: "Imported backup", active: false, disk_bytes: 24 * GB, ssh_port: 2230, source: "backup" }), sd); }
    else if (b.action === "delete") { snapJob("delete", 1500, () => { SNAP.points = SNAP.points.filter((q) => q.seq !== b.seq); }, sd); }
    else return json(res, { ok: false, error: "Unknown action." }, 400);
    return json(res, { ok: true, job: SNAP.job }, 202);
  }
  if (p === "/api/vms") return json(res, { ok: true, vms: SNAP.vms, job: SNAP.job });
  if (p === "/api/vm/clone" && m === "POST") {
    let b = {}; try { b = JSON.parse(body); } catch {}
    if (snapRunning() && !b.shutdown_first) return json(res, { ok: false, error: "Shut the Mac down first: restore points and clones are made while it is off." }, 409);
    snapJob("clone", 9000, () => SNAP.vms.push({ dir: "wsm-clone-" + String(b.label || "clone").toLowerCase().replace(/[^a-z0-9]+/g, "-"), label: b.label || "Clone", active: false, disk_bytes: 31 * GB, ssh_port: 2224 + SNAP.vms.length, mac: "52:54:00:aa:bb:0" + SNAP.vms.length, created: Math.floor(now() / 1000), source: b.from_seq ? "restore point " + b.from_seq : "the Mac as it was" }), !!b.shutdown_first);
    return json(res, { ok: true, job: SNAP.job }, 202);
  }
  if (p === "/api/vm/activate" && m === "POST") {
    let b = {}; try { b = JSON.parse(body); } catch {}
    if (snapRunning() && !b.shutdown_first) return json(res, { ok: false, error: "Shut the Mac down first: restore points and clones are made while it is off." }, 409);
    snapJob("activate", 2000, () => { SNAP.vms.forEach((v) => (v.active = v.dir === b.dir)); }, !!b.shutdown_first);
    return json(res, { ok: true, job: SNAP.job }, 202);
  }
  if (p.startsWith("/api/session")) {                              // full macOS session (docs/full-session.md)
    if (state() === "no-desktop") return json(res, { error: "not_found" }, 404);
    let b = {}; try { b = JSON.parse(body || "{}"); } catch {}
    const st = sessState();
    if (p === "/api/session" && m === "GET") return json(res, sessStatus());
    if (p === "/api/session/settings") {
      if (m === "POST") {
        if (b.account !== undefined && (!/^[a-z][a-z0-9_]{0,30}$/.test(b.account) || ["wsm", "root", "admin"].includes(b.account))) return json(res, { ok: false, error: "account must be 1-31 lowercase letters, digits or _, start with a letter, and not be wsm/root/admin" }, 400);
        Object.assign(SESS.settings, b);
      }
      return json(res, { ok: true, settings: SESS.settings });
    }
    if (p === "/api/session/shortcut") { SESS.shortcut = String(body).indexOf("false") < 0; return json(res, { ok: true, shortcut: SESS.shortcut }); }
    if (p === "/api/session/start") {
      if (st !== "off" && st !== "failed") return json(res, { ok: true, status: sessStatus() }, 202);
      if (PROF.enabled && !(PROF.active.cpus >= PROF.desktop.cpus && PROF.active.memory_mib >= PROF.desktop.memory_mib) && !b.restart_for_profile)
        return json(res, { ok: false, error: "restart_required", profile: "desktop", from: { ...PROF.active, name: profName(PROF.active) }, to: { name: "desktop", ...PROF.desktop }, message: "Restart macOS with more resources?" }, 409);
      if (b.restart_for_profile) PROF.active = { name: "desktop", ...PROF.desktop };
      SESS.t0 = now(); SESS.stopT0 = 0; SESS.passwordSaved = true; SESS.desktopOpen = true;
      return json(res, { ok: true, status: sessStatus() }, 202);
    }
    if (p === "/api/session/stop") { SESS.stopT0 = now(); return json(res, { ok: true, status: sessStatus() }, 202); }
    if (p === "/api/session/show") { SESS.desktopOpen = true; return json(res, { ok: true }); }
  }
  if (p.startsWith("/api/net/")) return netApi(p, m, body, res);
  if (p === "/api/vm/status") return json(res, vmStatus());
  if (p === "/api/provision/status") return json(res, { ...setupProgress(), vm_exists: !["fresh", "installing"].includes(state()) });
  if (p === "/api/windows") return json(res, openWindows());
  if (p === "/api/apps" && m === "GET") return json(res, appList());
  if (p === "/api/apps/install/status") return json(res, state() === "app-installing" && !S.appJob ? (S.appJob = { id: ++S.jobs, t0: now(), file: "Pixelmator.dmg", pinned: true }, installStatus()) : installStatus());
  if (p === "/api/apps/install" || p === "/api/apps/add-builtin") { S.appJob = { id: ++S.jobs, t0: now(), file: body.split(/[\\/]/).pop() }; return json(res, { ok: true, job: S.jobs }); }
  if (p === "/api/apps/launch") return json(res, { ok: true });
  if (p === "/api/apps/check") return json(res, { ok: true, reason: "running" });
  if (p === "/api/apps/remove") return json(res, { ok: true });
  if (p === "/api/dialog/pick-app") return json(res, { ok: true, path: "C:\\Users\\you\\Downloads\\Transmit.dmg" });
  if (p === "/api/vm/start") { S.scenario = "ready"; return json(res, { ok: true }); }
  if (p === "/api/vm/sleep") { S.scenario = "paused"; return json(res, { ok: true }); }
  if (p === "/api/vm/stop") { S.scenario = "stopped"; return json(res, { ok: true }); }
  if (p === "/api/vm/busy") {   // keep-awake leases (docs/wsm-build.md); the mock keeps them without expiry
    S.leases ??= {};
    if (m === "POST") { try { const b = JSON.parse(body); if (b.ttl_s === 0) delete S.leases[b.id]; else S.leases[b.id] = { id: b.id, reason: b.reason ?? "", age_s: 0, expires_in_s: b.ttl_s ?? 120 }; } catch { return json(res, { ok: false, error: "expected a JSON object" }, 400); } }
    const leases = Object.values(S.leases);
    return json(res, { busy: leases.length > 0, leases });
  }
  if (p === "/api/vm/compact" || p === "/api/fs/open") return json(res, { ok: true });
  if (p === "/api/diagnostics/export") return json(res, { ok: true, path: "C:\\Users\\you\\Desktop\\wsm-diagnostics.zip" });
  if (p === "/api/system/storage") return json(res, { drive: "F:", bus: "nvme", spinning: false, slow: S.plan.includes("hdd") });
  if (p === "/api/settings/gpu") {
    if (m === "POST") { S.gpu = body === "auto" ? "" : body.trim(); return json(res, { ok: true, restart_needed: state() === "ready" }); }
    return json(res, { selected: S.gpu || "", active: "NVIDIA GeForce RTX 3060", experimental: true, running: state() === "ready",
      adapters: [{ name: "NVIDIA GeForce RTX 3060", id: "10de:2503", vram_mb: 12288, experimental: false }, { name: "AMD Radeon RX 5700", id: "1002:731f", vram_mb: 8176, experimental: true }] });
  }
  if (p === "/api/settings/resources") {
    if (m === "POST" && PROF.enabled) return json(res, { ok: false, error: "Resource profiles are on. Change the sizes under Resource profiles instead." }, 409);
    if (m === "POST") { const [c, mem] = body.split(" ").map(Number); S.res = { cpus: c, memory_mib: mem }; return json(res, { ok: true, restart_needed: state() === "ready" }); }
    return json(res, { cpus: S.res.cpus, memory_mib: S.res.memory_mib, host_cpus: 16, host_mib: 32768, max_cpus: 12, max_mib: 20480, running: state() === "ready" });
  }
  if (p === "/api/settings/ui-scale") { if (m === "POST") { S.scale = body; return json(res, { ok: true }); } return json(res, { setting: S.scale, scale: 150 }); }
  if (p === "/api/settings/idle-shutdown") { if (m === "POST") { S.toggles.idle = body === "on"; return json(res, { ok: true }); } return json(res, { enabled: S.toggles.idle, host_mib: 16384 }); }
  if (p === "/api/settings/notifications") {
    if (m === "POST") { if (body === "on" || body === "off") S.notify.enabled = body === "on"; else { try { Object.assign(S.notify, JSON.parse(body)); } catch { return json(res, { ok: false, error: "bad settings" }, 400); } } return json(res, { ok: true, settings: S.notify }); }
    return json(res, S.notify);
  }
  if (p === "/api/notify/test" && m === "POST") return json(res, { ok: true });
  if (p === "/api/settings/second-display") {   // docs/multi-display.md: real extra Mac displays for Desktop mode
    if (m === "POST") {
      try {
        const b = JSON.parse(body);
        if (b.mode !== undefined && !["off", "auto", "on"].includes(b.mode)) return json(res, { ok: false, error: "mode must be off, auto or on" }, 400);
        if (b.count !== undefined) S.second.count = Math.min(2, Math.max(1, Number(b.count) | 0));
        if (b.mode !== undefined) S.second.mode = b.mode;
        if (b.main_monitor !== undefined) S.second.main_monitor = Math.min(15, Math.max(-1, Number(b.main_monitor) | 0));
        if (Array.isArray(b.displays)) b.displays.slice(0, 2).forEach((d, i) => { S.second.displays[i] = { monitor: d.monitor ?? -1, width: d.width ?? 0, height: d.height ?? 0 }; });
      } catch { return json(res, { ok: false }, 400); }
    }
    const want = S.second.mode === "off" ? 0 : S.second.count;
    return json(res, { ok: true, settings: S.second, restart_needed: want > 0 && !S.second.vnc, vnc: { head2: !!S.second.vnc, head3: false },
      monitors: [{ x: 0, y: 0, width: 2560, height: 1440, scale: 1, primary: true }, { x: 2560, y: 0, width: 1920, height: 1080, scale: 1, primary: false }, { x: 4480, y: 0, width: 1920, height: 1080, scale: 1, primary: false }],
      plan: { main: 0, monitors: [1, 2].slice(0, want), sizes: ["1920x1080", "1920x1080"].slice(0, want) }, state: null });
  }
  if (p === "/api/settings/links") {
    if (m === "POST") { try { Object.assign(S.links, JSON.parse(body)); } catch { return json(res, { ok: false, error: "bad settings" }, 400); } return json(res, { ok: true, settings: S.links }); }
    return json(res, S.links);
  }
  if (p === "/api/open-url" && m === "POST") { const ok = /"url":"(https?|mailto|tel):/.test(body) || /^(https?|mailto|tel):/.test(body); return json(res, ok ? { ok: true } : { ok: false, error: "That link isn't allowed (only http, https, mailto and tel)." }, ok ? 200 : 400); }
  if (p === "/api/settings/auto-start") { if (m === "POST") { S.toggles.auto = body === "on"; return json(res, { ok: true }); } return json(res, { enabled: S.toggles.auto }); }
  if (p === "/api/usb/devices") return json(res, { ok: true, devices: [{ kind: "iphone", vendor: 0x05ac, product: 0x12a8, bus: 1, address: 7, attached: false }] });
  if (p === "/api/usb/attach" || p === "/api/usb/detach") return json(res, { ok: true });
  if (p === "/api/update/status") return json(res, { current: "0.2.6", latest: S.update.available ? "0.2.7" : "0.2.6", available: S.update.available, checking: S.update.checking, installing: false, automatic: S.toggles.update_auto, winget: true, checked_at: S.update.checked_at, error: "" });
  if (p === "/api/update/check") { S.update.checking = true; setTimeout(() => { S.update.checking = false; S.update.available = true; S.update.checked_at = Math.floor(now() / 1000); }, 1500); return json(res, { ok: true }); }
  if (p === "/api/update/auto") { S.toggles.update_auto = body === "on"; return json(res, { ok: true }); }
  if (p === "/api/update/install") return json(res, { ok: true });
  if (p === "/api/setup/plan") return json(res, plan());
  if (p === "/api/setup/storage") return json(res, { ok: false });
  if (p === "/api/setup/progress") return json(res, setupProgress());
  if (p === "/api/setup/begin") { S.scenario = "installing"; S.started = now(); S.pin = null; return json(res, { ok: true }); }
  if (p === "/api/health") return json(res, { status: "ok", version: "0.1.0", service: "wsmd" });
  json(res, { error: "not_found" }, 404);
}


// GET /api/events like wsmd (src/wsm-runtime/include/wsm/api_events.hpp): "state" {vm, setup, windows} when it
// changes (looked at every second), "ping" every 2 s otherwise. The mock takes any token, or none.
function events(req, res) {
  res.writeHead(200, { "Content-Type": "text/event-stream; charset=utf-8", "Cache-Control": "no-cache", Connection: "close" });
  res.write("retry: 2000\n\n");
  let last = "", id = 0, quiet = 0;
  const tick = () => {
    const now = JSON.stringify({ vm: vmStatus(), setup: { ...setupProgress(), vm_exists: !["fresh", "installing"].includes(state()) }, windows: openWindows() });
    if (now !== last) { last = now; quiet = 0; res.write(`id: ${++id}\nevent: state\ndata: ${now}\n\n`); }
    else if (++quiet >= 2) { quiet = 0; res.write(`event: ping\ndata: {"status_age_ms":0}\n\n`); }
  };
  tick();
  const timer = setInterval(tick, 1000);
  req.on("close", () => clearInterval(timer));
}

http.createServer((req, res) => {
  const url = new URL(req.url, "http://x");
  let chunks = []; req.on("data", (c) => chunks.push(c)); req.on("end", () => {
    const body = Buffer.concat(chunks).toString();
    const q = url.searchParams;
    if (q.get("scenario")) { if (q.get("scenario").startsWith("snapshots")) snapReset(q.get("scenario")); PROF.enabled = q.get("scenario") === "profiles"; PROF.active = { name: "lean", ...PROF.lean }; PROF.job = null; PROF.error = ""; DESK.active = q.get("scenario") === "desktop"; HK.text = "Ctrl+Alt+M"; S.scenario = q.get("scenario"); S.started = now(); S.pin = q.get("p") != null ? Number(q.get("p")) : null; S.speed = Number(q.get("speed") || 1); S.plan = q.get("plan") || ""; S.appJob = null; }
    if (q.get("scenario")) { MAC.files = q.get("files") === "1"; MAC.dev = q.get("dev") || "full"; MAC.devCheckedAt = q.get("dev") === "off" ? 0 : (q.get("checked") === "0" ? 0 : now() - 95000); MAC.devRefreshing = 0; MAC.installed = q.get("wsmfs") !== "missing"; MAC.clipTo = q.get("clip") === "1" ? now() - 140000 : -1; MAC.clipFrom = q.get("clip") === "1" ? now() - 25000 : -1; }
    if (q.get("scenario")) {
      NET.mode = q.get("net") === "bridged" ? "bridged" : "nat"; NET.npcap = q.get("npcap") === "1"; NET.testFail = q.get("netfail") === "1"; NET.forwards = q.get("fwd") ? [{ proto: "tcp", bind: "127.0.0.1", host: 8080, guest: 80, label: "Dev server" }, { proto: "tcp", bind: "0.0.0.0", host: 3000, guest: 3000, label: "Next.js" }, { proto: "udp", bind: "0.0.0.0", host: 5353, guest: 5353, label: "mDNS" }] : [];
      NET.adapter = NET.mode === "bridged" && q.get("adapter") !== "none" ? "{8A3F-WIFI}" : ""; NET.applied = q.get("applied") || (NET.mode === "bridged" && NET.npcap ? "bridged" : "nat");
    }
    if (q.get("scenario")) { SESS.t0 = 0; SESS.stopT0 = 0; SESS.desktopOpen = false; SESS.passwordSaved = false; SESS.fail = q.get("fail") === "1"; Object.assign(SESS.settings, { account: "wsmfull", sign_in: q.get("signin") || "login_window", admin: false }); }
    if (url.pathname === "/api/events" && req.method === "GET") return events(req, res);
    if (url.pathname.startsWith("/api/")) return api(req, res, url, body);
    if (url.pathname === "/mock") {
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      return res.end(`<!doctype html><meta charset=utf-8><title>Mock wsmd</title><body style="font:14px Segoe UI,sans-serif;max-width:720px;margin:32px auto"><h1>Mock wsmd</h1>
<p>Current: <b>${S.scenario}</b>. Choose a scenario, then open or restart the WSM Manager (it talks to 127.0.0.1:17421).</p><ul>
${Object.entries(SCENARIOS).map(([k, v]) => `<li><a href="/mock?scenario=${k}">${k}</a> &ndash; ${v}</li>`).join("")}</ul>
<p>Plan variants for the setup Review step: add <code>&amp;plan=hdd</code>, <code>lowspace</code>, <code>whpx</code>, <code>arm</code>, <code>reuse</code>.</p>`);
    }
    res.writeHead(404, { "Content-Type": "application/json" }); res.end('{"ok":false,"error":"not found"}');
  });
}).listen(PORT, "127.0.0.1", () => console.log(`Mock wsmd on http://127.0.0.1:${PORT}/mock`));
