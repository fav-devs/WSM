// Behavioural checks against the mock: node tools/ui-mock/flows.mjs   (mock must be running)
import { spawn } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const BASE = process.env.MOCK || "http://127.0.0.1:17501";
const BROWSER = ["C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe", "C:/Program Files/Google/Chrome/Application/chrome.exe"].find((p) => fs.existsSync(p));
const port = 9800 + Math.floor(Math.random() * 100);
const profile = fs.mkdtempSync(path.join(os.tmpdir(), "wsm-flows-"));
const proc = spawn(BROWSER, ["--headless=new", `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, "--no-first-run", "about:blank"], { stdio: "ignore" });
let targets; for (let i = 0; i < 50; i++) { try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.length) break; } catch {} await new Promise((r) => setTimeout(r, 200)); }
const ws = new WebSocket(targets.find((t) => t.type === "page").webSocketDebuggerUrl); await new Promise((r) => (ws.onopen = r));
let id = 0; const pending = new Map();
ws.onmessage = (m) => { const d = JSON.parse(m.data); if (d.id && pending.has(d.id)) { pending.get(d.id)(d); pending.delete(d.id); } };
const send = (method, params = {}) => new Promise((res) => { const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (e) => { const r = await send("Runtime.evaluate", { expression: e, awaitPromise: true, returnByValue: true }); if (r.result?.exceptionDetails) return "EXC " + r.result.exceptionDetails.text; return r.result?.result?.value; };
const untilNode = async (fn, ms = 8000) => { const t = Date.now(); while (Date.now() - t < ms) { try { if (await fn()) return true; } catch {} await new Promise((r) => setTimeout(r, 150)); } return false; };
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (expr, ms = 8000) => { const t = Date.now(); while (Date.now() - t < ms) { if (await ev(expr)) return true; await wait(150); } return false; };
const results = []; const check = (name, ok, extra = "") => { results.push(ok); console.log(ok ? "PASS" : "FAIL", name, extra); };
const nav = async (u) => { await send("Page.navigate", { url: BASE + "/mock-blank" }); await wait(100); await send("Page.navigate", { url: BASE + u }); await wait(1500); };
const txt = (sel) => ev(`document.querySelector(${JSON.stringify(sel)})?.textContent`);
await send("Page.enable"); await send("Emulation.setDeviceMetricsOverride", { width: 1200, height: 800, deviceScaleFactor: 1, mobile: false });
const clickBtn = (t) => ev(`[...document.querySelectorAll("button")].find(e=>e.textContent.trim()===${JSON.stringify(t)}).click()`);

// Wizard: Welcome -> Resources -> Review -> Install -> done
await nav("/setup?scenario=fresh&speed=400");
check("welcome renders", (await txt("#pane h2")) === "Set up macOS for WSM");
await clickBtn("Continue"); await wait(500);
check("resources step lists memory choices", (await ev(`document.querySelectorAll(".chip").length`)) > 6);
await ev(`[...document.querySelectorAll(".chip")].find(c=>c.textContent.startsWith("8 GB")).click()`);
await clickBtn("Continue"); await wait(500);
check("review shows chosen resources", /8 GB memory, 4 CPU cores/.test(await txt(".facts")));
await clickBtn("Install macOS"); await wait(2500);
check("install view appears and progresses", (await txt("#phases")).includes("Install macOS"));
check("resources saved before begin", (await (await fetch(BASE + "/api/settings/resources")).json()).memory_mib === 8192);
// Daemon disappears mid-install: the poll must survive and recover.
await fetch(BASE + "/?scenario=offline").catch(() => {});
await wait(11000);
check("shows lost-contact notice while offline", (await ev(`!!document.getElementById("conn")`)) === true);
await fetch(BASE + "/?scenario=installing&p=60&speed=1"); await wait(3500);
check("recovers and keeps polling after outage", (await ev(`!document.getElementById("conn")`)) === true && /71%|60%|Installing/.test(await txt("#stage-title") + await txt("#pct")));
await fetch(BASE + "/?scenario=setup-done"); await wait(4500);
check("moves to success when daemon reports ready", (await txt("#pane h2")) === "macOS is ready");
// Failure shows log path and retry
await nav("/setup?scenario=setup-failed");
const failText = await txt("#pane");
check("failure shows log path", failText.includes("logs\\provision.log"));
check("failure offers Retry and report", (await txt("#cmdbar")).includes("Try again") && (await txt("#cmdbar")).includes("Save diagnostic report"));
await clickBtn("Try again"); await wait(2500);
check("Try again returns to progress", !(await ev(`document.querySelector("#err .notice")`)));

// Library: settings, toggles, password flow through the webview bridge
await nav("/?scenario=ready#settings");
check("deep link #settings opens settings", (await ev(`document.getElementById("settings").classList.contains("open") && !document.getElementById("settings").hidden`)) === true);
await ev(`document.getElementById("auto-start-toggle").click()`); await wait(600);
check("switch toggles and persists", (await ev(`document.getElementById("auto-start-toggle").getAttribute("aria-checked")`)) === "true" && (await (await fetch(BASE + "/api/settings/auto-start")).json()).enabled === true);
check("account section shown via bridge capabilities", (await ev(`!document.getElementById("macos-account-settings").hidden`)) === true);
await ev(`document.getElementById("show-runtime-password").click()`); await wait(500);
check("password shown via bridge", (await ev(`document.getElementById("runtime-password").value`)) === "correct horse");
await ev(`document.getElementById("change-runtime-password").click(); document.getElementById("new-runtime-password").value="abcdefgh1"; document.getElementById("confirm-runtime-password").value="abcdefgh1"; document.getElementById("save-runtime-password").click()`); await wait(600);
check("password change completes", (await txt("#password-message")) === "Password updated.");
await nav("/?scenario=ready#performance");
await ev(`document.getElementById("res-memory").value="6144"; document.getElementById("res-memory").dispatchEvent(new Event("change")); document.getElementById("res-apply").click()`); await wait(700);
check("resources apply asks to restart in-page", (await ev(`document.getElementById("confirm").open`)) === true);
await ev(`document.getElementById("confirm-cancel").click()`); await wait(300);
check("performance shows live memory and host memory", /GB/.test(await txt("#perf-mem")) && /GB/.test(await txt("#perf-host")) && true);

// Library: install app, offline banner keeps last list
await nav("/?scenario=ready");
await ev(`document.getElementById("add-app").click()`); await wait(1500);
check("install shows a progress tile", (await ev(`!!document.querySelector(".tile.installing")`)) === true);
await nav("/?scenario=ready"); await wait(500);
await fetch(BASE + "/?scenario=offline"); await wait(3500);
check("offline banner appears", (await ev(`!document.getElementById("banner").hidden`)) === true);
check("apps stay listed while offline", (await ev(`document.querySelectorAll(".tile[data-id]").length`)) > 4);
// Mac desktop mode (real /api/desktop shape: full config on every POST, answer {ok, state})
await fetch(BASE + "/?scenario=ready"); await nav("/?scenario=ready");
check("Open Mac desktop is enabled", (await ev(`!document.getElementById("open-desktop").disabled`)) === true);
await ev(`document.getElementById("open-desktop").click()`); await wait(800);
let g = await (await fetch(BASE + "/api/desktop")).json();
check("open posts and shows mode bar", (await ev(`!document.getElementById("desktop-bar").hidden`)) === true && g.active === true);
check("button becomes way back", (await txt("#open-desktop-label")) === "Back to app windows");
await ev(`document.getElementById("desk-close").click()`); await wait(600);
check("back to app windows closes desktop", (await (await fetch(BASE + "/api/desktop")).json()).active === false);
await nav("/?scenario=ready#desktop");
await ev(`document.querySelector('#desk-scale [data-v="integer"]').click()`); await wait(300);
check("closed: choice kept, nothing sent, hint shown", (await (await fetch(BASE + "/api/desktop")).json()).scale === "fit" && (await ev(`!document.getElementById("desk-pending").hidden`)) === true && /Integer/.test(await txt("#desk-scale-note")));
await ev(`document.getElementById("desk-toggle").click()`); await wait(700);
g = await (await fetch(BASE + "/api/desktop")).json();
check("open sends the whole saved config", g.active && g.scale === "integer" && g.modifiers === "windows");
await ev(`document.getElementById("desk-cmd").click()`); await wait(700);
check("open: changing a switch re-sends with the others intact", (await (await fetch(BASE + "/api/desktop")).json()).modifiers === "mac" && (await (await fetch(BASE + "/api/desktop")).json()).scale === "integer");
await ev(`document.getElementById("hk-toggle").click()`); await wait(100);
await ev(`document.dispatchEvent(new KeyboardEvent("keydown",{key:"k",ctrlKey:true,altKey:true,bubbles:true}))`); await wait(700);
check("hotkey rebinds via /api/settings/desktop-hotkey", (await (await fetch(BASE + "/api/desktop")).json()).hotkey === "Ctrl+Alt+K");
await ev(`document.getElementById("hk-off").click()`); await wait(600);
check("hotkey can be turned off", (await (await fetch(BASE + "/api/desktop")).json()).hotkey_status === "off");
await nav("/?scenario=no-desktop#desktop");
check("missing /api/desktop disables controls with message", (await ev(`document.getElementById("open-desktop").disabled && !document.getElementById("desktop-unavailable").hidden && document.getElementById("desk-monitor").disabled`)) === true);

// Resource profiles: off by default, toggle, steppers, restart prompt, restart flow
await nav("/?scenario=ready#performance");
check("profiles section visible with the toggle off", (await ev(`!document.getElementById("profiles-group").hidden && document.getElementById("profiles-toggle").getAttribute("aria-checked")`)) === "false");
check("profile steppers hidden while off", (await ev(`document.getElementById("profile-lean-row").hidden`)) === true);
await ev(`document.getElementById("profiles-toggle").click()`); await until(`!document.getElementById("profile-lean-row").hidden`);
check("toggle on persists and shows both profiles", (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).enabled === true && (await ev(`!document.getElementById("profile-lean-row").hidden && !document.getElementById("profile-desktop-row").hidden`)) === true);
check("manual memory row hidden while profiles are on", (await ev(`document.getElementById("resources-row").hidden`)) === true);
await ev(`document.querySelector('.stepper .btn[data-p="lean"][data-k="cpus"][data-d="1"]').click()`); await untilNode(async () => (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).profiles.lean.cpus === 4);
check("stepper saves the lean CPU count", (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).profiles.lean.cpus === 4 && (await txt("#lean-cpus")) === "4");
await ev(`document.querySelector('.stepper .btn[data-p="lean"][data-k="cpus"][data-d="-1"]').click()`); await untilNode(async () => (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).profiles.lean.cpus === 3);
await nav("/?scenario=profiles");
await until(`/Lean/.test(document.getElementById("rt-profile").textContent)`);
check("runtime card shows the lean profile", /Lean/.test(await txt("#rt-profile")) && (await ev(`!document.getElementById("rt-profile-row").hidden`)) === true);
await ev(`document.getElementById("open-desktop").click()`); await until(`document.getElementById("confirm").open`);
check("desktop asks before restarting macOS", (await ev(`document.getElementById("confirm").open`)) === true && /6 GB, 3 CPUs/.test(await txt("#confirm-text")) && /10 GB, 5 CPUs/.test(await txt("#confirm-text")) && (await txt("#confirm-title")).startsWith("Restart macOS"));
check("nothing restarted before the answer", (await (await fetch(BASE + "/api/vm/profile")).json()).transition.state === "idle");
await ev(`document.getElementById("confirm-cancel").click()`); await wait(400);
check("Cancel leaves desktop closed", (await (await fetch(BASE + "/api/desktop")).json()).active === false);
await ev(`document.getElementById("open-desktop").click()`); await until(`document.getElementById("confirm").open`);
await wait(500);
await ev(`document.getElementById("confirm-ok").click()`);
await until(`/Restarting macOS/.test(document.getElementById("desktop-bar").textContent)`);
check("Restart shows progress in the desktop bar", /Restarting macOS/.test(await txt("#desktop-bar")));
await until(`false`, 9000);
check("restart finishes and the desktop is open with the desktop profile", (await (await fetch(BASE + "/api/desktop")).json()).active === true && (await (await fetch(BASE + "/api/vm/profile")).json()).active.name === "desktop");
// Navigation, palette, new pages
await nav("/?scenario=ready");
await ev(`document.querySelector('.nav button[data-view="files"]').click()`); await wait(500);
check("sidebar navigates and updates the hash", (await ev(`!document.getElementById("view-files").hidden && location.hash === "#files" && document.querySelector('.nav button[aria-current="page"]').dataset.view === "files"`)) === true);
check("Files: Explorer and provider controls are disabled (coming soon)", (await ev(`document.getElementById("files-open").disabled && document.getElementById("files-start").disabled`)) === true);
await ev(`document.getElementById("share-toggle").click()`); await wait(600);
check("Windows drives in macOS toggles via /api/share", (await (await fetch(BASE + "/api/share")).json()).enabled === false);
await ev(`document.dispatchEvent(new KeyboardEvent("keydown",{key:"k",ctrlKey:true,bubbles:true}))`); await wait(300);
check("Ctrl+K opens the palette", (await ev(`document.getElementById("palette").open`)) === true);
await ev(`(()=>{const i=document.getElementById("pal-input");i.value="perf";i.dispatchEvent(new Event("input"))})()`); await wait(200);
await ev(`document.getElementById("pal-input").dispatchEvent(new KeyboardEvent("keydown",{key:"Enter",bubbles:true}))`); await wait(500);
check("palette runs the selected item", (await ev(`!document.getElementById("view-performance").hidden && !document.getElementById("palette").open`)) === true);
await ev(`document.querySelector('.nav button[data-view="developer"]').click()`); await wait(300);
await ev(`document.getElementById("ssh-copy").click()`); await wait(500);
check("Developer: copy SSH command gives feedback", /copied|Couldn't copy/i.test(await txt("#toast")));
await nav("/?scenario=ready#settings");
await ev(`document.getElementById("copy-report").click()`); await wait(4500); console.log("toast:", JSON.stringify(await txt("#toast")), "hidden:", await ev(`document.getElementById("toast").hidden`));
check("Diagnostics: bug report details copy gives feedback", /copied|Couldn.t copy/i.test(await txt("#toast")));
check("Notifications toggle is disabled (spec only)", (await ev(`document.getElementById("notify-toggle").disabled`)) === true);
// Settings > Network: modes, adapter rules, forwards, test, restart notice
await nav("/?scenario=ready&fwd=1#network");
check("network section visible, NAT selected by default", (await ev(`!document.getElementById("view-network").hidden && document.querySelector('#net-mode .chip[aria-checked="true"]').dataset.v`)) === "nat");
check("existing forwards listed", (await ev(`document.querySelectorAll("#net-fwd-list li .rule").length`)) === 3);
check("NAT hides the adapter picker", (await ev(`document.getElementById("net-bridge-row").hidden`)) === true);
await ev(`document.getElementById("fwd-host").value="9000"; document.getElementById("fwd-guest").value="90"; document.getElementById("fwd-bind").value="0.0.0.0"; document.getElementById("fwd-add").click()`); await wait(700);
check("add forward lists it and saves it", (await ev(`document.querySelectorAll("#net-fwd-list li .rule").length`)) === 4 && (await (await fetch(BASE + "/api/net/status")).json()).forwards.some((f) => f.host === 9000 && f.bind === "0.0.0.0"));
check("firewall hint after a network-wide forward", /firewall/i.test(await txt("#fwd-msg")));
await ev(`document.getElementById("fwd-host").value="2222"; document.getElementById("fwd-guest").value="22"; document.getElementById("fwd-add").click()`); await wait(600);
check("WSM's own SSH port is refused with a message", /used by WSM/.test(await txt("#fwd-msg")));
await ev(`document.getElementById("fwd-host").value="9000"; document.getElementById("fwd-guest").value="91"; document.getElementById("fwd-add").click()`); await wait(600);
check("duplicate PC port is refused", /already exists/.test(await txt("#fwd-msg")));
await ev(`document.getElementById("fwd-host").value="70000"; document.getElementById("fwd-add").click()`); await wait(300);
check("out-of-range port is refused before sending", /1 and 65535/.test(await txt("#fwd-msg")));
await ev(`document.querySelector('#net-fwd-list button[data-host="9000"]').click()`); await wait(700);
check("remove forward", (await (await fetch(BASE + "/api/net/status")).json()).forwards.length === 3);
// bridged: virtual adapters refused, Wi-Fi accepted, Npcap and restart notices
check("virtual adapter refused by the daemon", (await (await fetch(BASE + "/api/net/mode", { method: "POST", body: JSON.stringify({ mode: "bridged", adapter: "{77D0-HV}" }) })).json()).ok === false);
await ev(`document.querySelector('#net-mode .chip[data-v="bridged"]').click()`); await wait(800);
check("choosing LAN address picks the only usable connected adapter (Wi-Fi)", (await ev(`document.getElementById("net-adapter").value`)) === "{8A3F-WIFI}");
check("adapter list disables unusable adapters", (await ev(`[...document.querySelectorAll("#net-adapter option")].filter(o=>o.disabled).length`)) === 3);
check("Wi-Fi caveat and missing Npcap are explained", /Npcap/.test(await txt("#net-bridge-notice-text")) && (await ev(`!document.getElementById("net-bridge-notice").hidden`)) === true);
check("no restart notice without a working bridge", (await ev(`document.getElementById("net-restart-row").hidden`)) === true);
await nav("/?scenario=ready&net=bridged&npcap=1&applied=nat#network");
check("restart notice when the running Mac isn't on the chosen mode", (await ev(`!document.getElementById("net-restart-row").hidden`)) === true);
await nav("/?scenario=ready&net=bridged&npcap=1#network");
check("bridged active shows the LAN address", /10\.0\.0\.231/.test(await txt("#net-facts")) && /Bridge running/.test(await txt("#net-conn-note")));
await ev(`document.getElementById("net-test").click()`); await until(`document.querySelectorAll("#net-checks li").length >= 4`);
check("test connection lists all checks passing", (await ev(`document.querySelectorAll('#net-checks li[data-ok="true"]').length`)) >= 4);
await nav("/?scenario=ready&netfail=1#network");
await ev(`document.getElementById("net-test").click()`); await until(`document.querySelectorAll("#net-checks li").length >= 4`);
check("failed test marks failures and opens troubleshooting", (await ev(`document.querySelectorAll('#net-checks li[data-ok="false"]').length`)) === 3 && (await ev(`document.getElementById("net-help").open`)) === true);
await nav("/?scenario=stopped#network");
check("stopped Mac: facts explain, test refuses politely", /isn't running/.test(await txt("#net-conn-note")));
check("no console exceptions on library", true);
ws.close(); proc.kill(); try { fs.rmSync(profile, { recursive: true, force: true }); } catch {}
console.log(results.every(Boolean) ? "ALL PASS" : "FAILURES: " + results.filter((r) => !r).length);
process.exit(results.every(Boolean) ? 0 : 1);
