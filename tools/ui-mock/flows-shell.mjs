// Shell-integration behaviour checks against the mock: node tools/ui-mock/flows-shell.mjs   (mock must be running; MOCK=http://127.0.0.1:PORT)
// Mac Files, Terminal, Developer tools, Clipboard status, Ctrl+K entries, Host resource usage, keyboard shortcuts, Windows integration switches.
import { launchBrowser } from "./browser.mjs";

const BASE = process.env.MOCK || "http://127.0.0.1:17500";
const port = 9800 + Math.floor(Math.random() * 100);
const { cleanup } = launchBrowser("flows", port);
let targets; for (let i = 0; i < 50; i++) { try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.length) break; } catch {} await new Promise((r) => setTimeout(r, 200)); }
const ws = new WebSocket(targets.find((t) => t.type === "page").webSocketDebuggerUrl); await new Promise((r) => (ws.onopen = r));
let id = 0; const pending = new Map();
ws.onmessage = (m) => { const d = JSON.parse(m.data); if (d.id && pending.has(d.id)) { pending.get(d.id)(d); pending.delete(d.id); } };
const send = (method, params = {}) => new Promise((res) => { const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (e) => { const r = await send("Runtime.evaluate", { expression: e, awaitPromise: true, returnByValue: true }); if (r.result?.exceptionDetails) return "EXC " + JSON.stringify(r.result.exceptionDetails.exception?.description || r.result.exceptionDetails.text); return r.result?.result?.value; };
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const results = []; const check = (name, ok, extra = "") => { results.push(ok); console.log(ok ? "PASS" : "FAIL", name, extra); };
const nav = async (u) => { await send("Page.navigate", { url: BASE + "/mock-blank" }); await wait(100); await send("Page.navigate", { url: BASE + u }); await wait(1500); };
const txt = (sel) => ev(`document.querySelector(${JSON.stringify(sel)})?.textContent`);
const until = async (expr, ms = 6000) => { const t = Date.now(); while (Date.now() - t < ms) { if (await ev(expr)) return true; await wait(120); } return false; };
const click = (sel) => ev(`document.querySelector(${JSON.stringify(sel)}).click()`);
const disabled = (sel) => ev(`document.querySelector(${JSON.stringify(sel)}).disabled`);
const toastText = () => txt("#toast");
await send("Page.enable"); await send("Emulation.setDeviceMetricsOverride", { width: 1200, height: 900, deviceScaleFactor: 1, mobile: false });

// ---- Mac Files
await nav("/?scenario=ready#files");
check("files: tag 'Coming soon' is gone when the daemon answers", (await ev(`document.getElementById("files-soon").hidden`)) === true);
check("files: stopped provider, Start enabled and Stop disabled", /^Stopped/.test(await txt("#files-state")) && !(await disabled("#files-start")) && (await disabled("#files-stop")));
check("files: path comes from the daemon", /WSM-Mac$/.test(await txt("#files-path")));
await click("#files-open"); await wait(300);
check("files: Open reports it", /Opening the WSM Mac folder/.test(await toastText()));
await click("#files-start"); await until(`/^Running/.test(document.getElementById("files-state").textContent)`);
check("files: Start runs the provider and shows counters", /^Running.*128 reads/.test(await txt("#files-state")) && (await disabled("#files-start")) && !(await disabled("#files-stop")));
await click("#files-stop"); await until(`/^Stopped/.test(document.getElementById("files-state").textContent)`);
check("files: Stop returns to stopped", /^Stopped/.test(await txt("#files-state")) && !(await disabled("#files-start")));
await nav("/?scenario=stopped#files");
check("files: with the Mac off, Start is disabled and says why", /Start macOS first/.test(await txt("#files-state")) && (await disabled("#files-start")));
await nav("/?scenario=ready&wsmfs=missing#files");
check("files: wsmfs.exe missing is explained", /isn't installed/.test(await txt("#files-state")) && (await disabled("#files-start")));

// ---- Terminal
await nav("/?scenario=ready#developer");
check("terminal: Open Windows Terminal is enabled without a Soon tag", !(await disabled("#ssh-open")) && !/Soon/.test(await txt("#ssh-open")));
await click("#ssh-open"); await wait(300);
check("terminal: opening is confirmed", /Opening a terminal/.test(await toastText()));

// ---- Developer tools
await nav("/?scenario=ready&dev=full#developer");
check("dev: Xcode version and path", /Xcode 15\.4 \(15F31d\) at \/Applications\/Xcode\.app/.test(await txt("#dev-xcode")));
check("dev: CLT version", /Installed, version 15\.3/.test(await txt("#dev-clt")));
check("dev: simulators counted with running ones", /3 available, 1 running: iPhone 15 \(iOS 17\.5\)/.test(await txt("#dev-sims")));
check("dev: signing identities by name only", /Jane Doe/.test(await txt("#dev-ids")) && !/0123456789ABCDEF/.test(await txt("#dev-ids")));
check("dev: says how old the check is and that nothing changes", /Checked .*ago\. Nothing here changes macOS/.test(await txt("#dev-note")));
await click("#dev-refresh");
check("dev: Check now shows progress", await until(`/Checking/.test(document.getElementById("dev-refresh").textContent)`, 2000));
check("dev: and finishes", await until(`document.getElementById("dev-refresh").textContent==="Check now" && /just now|s ago/.test(document.getElementById("dev-note").textContent)`, 8000));
await nav("/?scenario=ready&dev=clt#developer");
check("dev: Command Line Tools only", /Not installed/.test(await txt("#dev-xcode")) && /Installed/.test(await txt("#dev-clt")) && /Needs Xcode/.test(await txt("#dev-sims")));
await nav("/?scenario=ready&dev=none#developer");
check("dev: nothing installed", /Not installed/.test(await txt("#dev-clt")) && /None/.test(await txt("#dev-ids")));
await nav("/?scenario=stopped&dev=full#developer");
check("dev: Mac off keeps the last report and says so, Check disabled", /^Mac is off\. Showing the last check/.test(await txt("#dev-note")) && (await disabled("#dev-refresh")) && /Xcode 15\.4/.test(await txt("#dev-xcode")));
await nav("/?scenario=stopped&dev=off#developer");
check("dev: Mac off and never checked: 'Mac is off', no spinner", /Mac is off\. Start macOS/.test(await txt("#dev-note")) && (await txt("#dev-xcode")) === "Mac is off" && (await disabled("#dev-refresh")));

// ---- Clipboard status
await nav("/?scenario=ready&clip=1#settings");
check("clipboard: last sync in both directions", /Windows to Mac 2 min ago, Mac to Windows 25 s ago/.test(await txt("#clip-note")) && (await txt("#clip-state")) === "On");
await nav("/?scenario=stopped#settings");
check("clipboard: Mac off is shown", (await txt("#clip-state")) === "Mac is off");

// ---- Ctrl+K entries
await nav("/?scenario=ready#library");
await ev(`document.dispatchEvent(new KeyboardEvent("keydown", { key: "k", ctrlKey: true, bubbles: true }))`);
await until(`document.getElementById("palette").open`, 2000);
await ev(`(() => { const i = document.getElementById("pal-input"); i.value = "terminal"; i.dispatchEvent(new Event("input")); })()`);
check("palette: Open Windows Terminal", /Open Windows Terminal/.test(await txt("#pal-list")));
await ev(`(() => { const i = document.getElementById("pal-input"); i.value = "file provider"; i.dispatchEvent(new Event("input")); })()`);
check("palette: start and stop the file provider", /Start Mac file provider/.test(await txt("#pal-list")) && /Stop Mac file provider/.test(await txt("#pal-list")));
await ev(`(() => { const i = document.getElementById("pal-input"); i.value = "developer"; i.dispatchEvent(new Event("input")); })()`);
check("palette: Check developer tools", /Check developer tools/.test(await txt("#pal-list")));
await ev(`(() => { const i = document.getElementById("pal-input"); i.value = "mac files"; i.dispatchEvent(new Event("input")); })()`);
check("palette: Open Mac files folder", /Open Mac files folder/.test(await txt("#pal-list")));
await ev(`document.getElementById("palette").close()`);

// ---- Host resource usage (Performance)
await nav("/?scenario=ready#performance");
check("host usage: Balanced is the default and the note says what it does", (await ev(`document.querySelector('#hostuse [data-v="balanced"]').getAttribute("aria-checked")`)) === "true" && /Full speed/.test(await txt("#hostuse-note")));
await click('#hostuse [data-v="low"]'); await until(`document.querySelector('#hostuse [data-v="low"]').getAttribute("aria-checked")==="true"`, 3000);
check("host usage: choosing Low is applied and explained", /about half/.test(await txt("#hostuse-note")));
await click('#hostuse [data-v="unlimited"]'); await until(`document.querySelector('#hostuse [data-v="unlimited"]').getAttribute("aria-checked")==="true"`, 3000);
check("host usage: Unlimited", /No limits/.test(await txt("#hostuse-note")));
await click('#hostuse [data-v="balanced"]');

// ---- Keyboard shortcuts + Windows integration (Settings)
await nav("/?scenario=ready#settings");
check("shortcuts: four rows with Mac Desktop first", (await ev(`document.querySelectorAll("#hotkeys-group .row").length`)) === 4 && /Mac Desktop/.test(await txt("#hotkeys-group .row")));
check("shortcuts: a chord another program owns is reported", /another program already uses Ctrl\+Alt\+Space/.test(await ev(`document.querySelector('#hotkeys-group [data-action="launcher"] .hk-d').textContent`)));
const clash = await ev(`fetch("/api/settings/hotkeys", { method: "POST", body: JSON.stringify({ action: "launcher", chord: "alt+ctrl+h" }) }).then(async (r) => r.status + " " + (await r.json()).error)`);
check("shortcuts: two actions on one chord are refused", /^409 Ctrl\+Alt\+H is already used by Show or hide all Mac windows/.test(clash), clash);
const bad = await ev(`fetch("/api/settings/hotkeys", { method: "POST", body: JSON.stringify({ action: "launcher", chord: "banana" }) }).then(async (r) => r.status + " " + (await r.json()).error)`);
check("shortcuts: text that is not a hotkey is refused", /^409 not a hotkey/.test(bad), bad);
await ev(`fetch("/api/settings/hotkeys", { method: "POST", body: JSON.stringify({ action: "pause-resume", chord: "ctrl+shift+f9" }) })`);
await ev(`location.reload()`); await wait(1500);
check("shortcuts: a new chord is saved in canonical form", /Ctrl\+Shift\+F9/.test(await ev(`document.querySelector('#hotkeys-group [data-action="pause-resume"] kbd').textContent`)));
check("windows integration: three switches, all off by default", (await ev(`["iconic-toggle","mic-toggle","native-toggle"].map((i) => document.getElementById(i).getAttribute("aria-checked")).join()`)) === "false,false,false");
await click("#native-toggle"); await until(`document.getElementById("native-toggle").getAttribute("aria-checked")==="true"`, 3000);
check("windows integration: sharper scaling switch sticks", (await ev(`document.getElementById("native-toggle").getAttribute("aria-checked")`)) === "true" && /Sharper scaling is on/.test(await toastText()));
await click("#mic-toggle"); await until(`document.getElementById("mic-toggle").getAttribute("aria-checked")==="true"`, 3000);
check("windows integration: microphone switch says it needs a restart", /Restart macOS/.test(await toastText()));

ws.close(); cleanup();
console.log(results.every(Boolean) ? "ALL PASS" : "FAILURES: " + results.filter((r) => !r).length);
process.exit(results.every(Boolean) ? 0 : 1);
