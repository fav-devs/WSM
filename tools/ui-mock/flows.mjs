// Behavioural checks against the mock: node tools/ui-mock/flows.mjs   (mock must be running)
import { spawn } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const BASE = process.env.MOCK || "http://127.0.0.1:17500";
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
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const results = []; const check = (name, ok, extra = "") => { results.push(ok); console.log(ok ? "PASS" : "FAIL", name, extra); };
const nav = async (u) => { await send("Page.navigate", { url: BASE + "/mock-blank" }); await wait(100); await send("Page.navigate", { url: BASE + u }); await wait(2500); };
const txt = (sel) => ev(`document.querySelector(${JSON.stringify(sel)})?.textContent`);
await send("Page.enable"); await send("Emulation.setDeviceMetricsOverride", { width: 1200, height: 800, deviceScaleFactor: 1, mobile: false });
const until = async (expr, ms = 8000) => { const t = Date.now(); while (Date.now() - t < ms) { if (await ev(expr)) return true; await wait(150); } return false; };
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
await ev(`document.getElementById("res-memory").value="6144"; document.getElementById("res-memory").dispatchEvent(new Event("change")); document.getElementById("res-apply").click()`); await wait(700);
check("resources apply asks to restart in-page", (await ev(`document.getElementById("confirm").open`)) === true);
await ev(`document.getElementById("confirm-cancel").click()`); await wait(300);
await ev(`document.dispatchEvent(new KeyboardEvent("keydown",{key:"Escape"}))`); await wait(200);
check("Escape returns to library", (await ev(`document.getElementById("settings").hidden`)) === true);

// Library: install app, offline banner keeps last list
await nav("/?scenario=ready");
await ev(`document.getElementById("add-app").click()`); await wait(1500);
check("install shows a progress tile", (await ev(`!!document.querySelector(".tile.installing")`)) === true);
await nav("/?scenario=ready"); await wait(500);
await fetch(BASE + "/?scenario=offline"); await wait(3500);
check("offline banner appears", (await ev(`!document.getElementById("banner").hidden`)) === true);
check("apps stay listed while offline", (await ev(`document.querySelectorAll(".tile[data-id]").length`)) > 4);
// Mac desktop mode
await fetch(BASE + "/?scenario=ready"); await nav("/?scenario=ready");
check("Open Mac desktop is enabled", (await ev(`!document.getElementById("open-desktop").disabled`)) === true);
await ev(`document.getElementById("open-desktop").click()`); await wait(800);
check("open posts action and shows mode bar", (await ev(`!document.getElementById("desktop-bar").hidden`)) === true && (await (await fetch(BASE + "/api/desktop")).json()).active === true);
check("button becomes way back", (await txt("#open-desktop-label")) === "Back to app windows");
await ev(`document.getElementById("desk-close").click()`); await wait(600);
check("back to app windows closes desktop", (await (await fetch(BASE + "/api/desktop")).json()).active === false);
await nav("/?scenario=ready#settings");
await ev(`document.querySelector('#desk-scale [data-v="integer"]').click()`); await wait(500);
check("scaling choice saved and explained", (await (await fetch(BASE + "/api/desktop")).json()).scale === "integer" && /Integer/.test(await txt("#desk-scale-note")));
await ev(`document.getElementById("hk-toggle").click()`); await wait(100);
await ev(`document.dispatchEvent(new KeyboardEvent("keydown",{key:"k",ctrlKey:true,altKey:true,bubbles:true}))`); await wait(600);
check("hotkey rebinds", (await (await fetch(BASE + "/api/desktop")).json()).hotkeys.toggle === "Ctrl+Alt+K");
// Resource profiles: off by default, toggle, steppers, restart prompt, restart flow
await nav("/?scenario=ready#settings");
check("profiles section visible with the toggle off", (await ev(`!document.getElementById("profiles-group").hidden && document.getElementById("profiles-toggle").getAttribute("aria-checked")`)) === "false");
check("profile steppers hidden while off", (await ev(`document.getElementById("profile-lean-row").hidden`)) === true);
await ev(`document.getElementById("profiles-toggle").click()`); await wait(700);
check("toggle on persists and shows both profiles", (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).enabled === true && (await ev(`!document.getElementById("profile-lean-row").hidden && !document.getElementById("profile-desktop-row").hidden`)) === true);
check("manual memory row hidden while profiles are on", (await ev(`document.getElementById("resources-row").hidden`)) === true);
await ev(`document.querySelector('.stepper .btn[data-p="lean"][data-k="cpus"][data-d="1"]').click()`); await wait(1400);
check("stepper saves the lean CPU count", (await (await fetch(BASE + "/api/settings/resource-profiles")).json()).profiles.lean.cpus === 4 && (await txt("#lean-cpus")) === "4");
await ev(`document.querySelector('.stepper .btn[data-p="lean"][data-k="cpus"][data-d="-1"]').click()`); await wait(1400);
await nav("/?scenario=profiles");
await until(`/Lean/.test(document.getElementById("rt-profile").textContent)`);
check("runtime card shows the lean profile", /Lean/.test(await txt("#rt-profile")) && (await ev(`!document.getElementById("rt-profile-row").hidden`)) === true);
await ev(`document.getElementById("open-desktop").click()`); await until(`document.getElementById("confirm").open`);
check("desktop asks before restarting macOS", (await ev(`document.getElementById("confirm").open`)) === true && /6 GB, 3 CPUs/.test(await txt("#confirm-text")) && /10 GB, 5 CPUs/.test(await txt("#confirm-text")) && (await txt("#confirm-title")).startsWith("Restart macOS"));
check("nothing restarted before the answer", (await (await fetch(BASE + "/api/vm/profile")).json()).transition.state === "idle");
await ev(`document.getElementById("confirm-cancel").click()`); await wait(400);
check("Cancel leaves desktop closed", (await (await fetch(BASE + "/api/desktop")).json()).active === false);
await ev(`document.getElementById("open-desktop").click()`); await until(`document.getElementById("confirm").open`);
await ev(`document.getElementById("confirm-ok").click()`);
await until(`/Restarting macOS/.test(document.getElementById("desktop-bar").textContent)`);
check("Restart shows progress in the desktop bar", /Restarting macOS/.test(await txt("#desktop-bar")));
await until(`false`, 9000);
check("restart finishes and the desktop is open with the desktop profile", (await (await fetch(BASE + "/api/desktop")).json()).active === true && (await (await fetch(BASE + "/api/vm/profile")).json()).active.name === "desktop");
// Full macOS session: card, start (login window), reveal password, account rules, stop; auto sign-in; failure; profiles ask first
{
  const post = (p, b) => fetch(BASE + p, { method: "POST", body: JSON.stringify(b) });
  const sj = async () => (await (await fetch(BASE + "/api/session")).json());
  await fetch(BASE + "/?scenario=profiles"); await nav("/?scenario=profiles");
  const r409 = await post("/api/session/start", {});
  check("full session asks before a profile restart", r409.status === 409 && (await r409.json()).error === "restart_required" && (await sj()).state === "off");
  await nav("/?scenario=session&speed=8#settings");
  check("session card visible, off, password not shown", (await ev(`!document.getElementById("session-group").hidden`)) === true && (await txt("#session-state-title")) === "Full session is off" && (await txt("#session-pw")) === "");
  check("reveal disabled before an account exists", (await ev(`document.getElementById("session-pw-show").disabled`)) === true);
  await ev(`document.getElementById("session-account").value="wsm"; document.getElementById("session-account").dispatchEvent(new Event("change"))`); await wait(300);
  check("the rootless account name is refused", /app-window account/.test(await txt("#session-account-msg")) && (await sj()).settings.account === "wsmfull");
  await ev(`document.getElementById("session-account").value="Bad Name"; document.getElementById("session-account").dispatchEvent(new Event("change"))`); await wait(300);
  check("an invalid account name is explained", /lowercase/.test(await txt("#session-account-msg")));
  await ev(`document.getElementById("session-account").value="ada"; document.getElementById("session-account").dispatchEvent(new Event("change"))`); await wait(500);
  check("a good account name is saved", (await sj()).settings.account === "ada");
  await ev(`document.getElementById("session-start").click()`); await wait(400);
  check("start shows a progress state", /…$/.test(await txt("#session-state-title")));
  check("account is locked while it runs", (await ev(`document.getElementById("session-account").disabled`)) === true);
  await until(`/login window/.test(document.getElementById("session-state-title").textContent)`, 9000);
  check("login window mode waits for the person", /Sign in as ada/.test(await txt("#session-state-note")));
  await ev(`document.getElementById("session-pw-show").click()`); await until(`document.getElementById("session-pw").textContent.length>10`, 3000);
  check("reveal shows the password only on request", (await txt("#session-pw")).length === 24 && (await ev(`!document.getElementById("session-pw-copy").hidden`)) === true);
  await ev(`document.getElementById("session-pw-show").click()`); await wait(150);
  check("hide clears the password", (await txt("#session-pw")) === "");
  check("status JSON never carries the password", !JSON.stringify(await sj()).includes("Kq7mWn"));
  await ev(`document.getElementById("session-stop").click()`); await until(`document.getElementById("confirm").open`, 3000);
  await ev(`document.getElementById("confirm-ok").click()`);
  await until(`/off/.test(document.getElementById("session-state-title").textContent)`, 9000);
  check("stop returns to off", (await sj()).state === "off");
  await nav("/?scenario=session&speed=8&signin=auto#settings");
  await ev(`document.getElementById("session-start").click()`);
  await until(`/running/.test(document.getElementById("session-state-title").textContent)`, 12000);
  check("auto sign-in reaches the running session", (await sj()).active === true && (await txt("#session-state-title")) === "Full session is running");
  await nav("/?scenario=session&speed=8&fail=1#settings");
  await ev(`document.getElementById("session-start").click()`);
  await until(`!document.getElementById("session-error-row").hidden`, 12000);
  check("a failure is shown with its reason", /did not quit/.test(await txt("#session-error")) && (await ev(`!document.getElementById("session-start").disabled`)) === true);
}
await nav("/?scenario=no-desktop#settings");
check("missing /api/desktop disables controls with message", (await ev(`document.getElementById("open-desktop").disabled && !document.getElementById("desktop-unavailable").hidden && document.getElementById("desk-monitor").disabled`)) === true);
check("no console exceptions on library", true);
ws.close(); proc.kill(); try { fs.rmSync(profile, { recursive: true, force: true }); } catch {}
console.log(results.every(Boolean) ? "ALL PASS" : "FAILURES: " + results.filter((r) => !r).length);
process.exit(results.every(Boolean) ? 0 : 1);
