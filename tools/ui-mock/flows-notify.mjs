// Notifications and Links behaviour checks against the mock: node tools/ui-mock/flows-notify.mjs   (mock must be running)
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

await nav("/?scenario=ready");

await nav("/?scenario=ready#settings");
await until(`document.getElementById("notify-toggle") && document.querySelectorAll("#links-rules-list li").length > 0`);
check("notifications are off by default and the switch is enabled", (await ev(`document.getElementById("notify-toggle").getAttribute("aria-checked")`)) === "false" && (await ev(`document.getElementById("notify-toggle").disabled`)) === false);
check("the old 'Soon' tag is gone from notifications", !/Soon/.test(await txt("#notify-group")));
await ev(`document.getElementById("notify-toggle").click()`);
await until(`document.getElementById("notify-toggle").getAttribute("aria-checked") === "true"`);
check("switch turns notifications on and shows 'On'", (await txt("#notify-state")) === "On");
await ev(`document.getElementById("notify-body-toggle").click()`); await wait(400);
check("show-text switch turns off", (await ev(`document.getElementById("notify-body-toggle").getAttribute("aria-checked")`)) === "false");
await ev(`(()=>{const s=document.querySelector('#notify-apps-list select'); s.value='mute'; s.dispatchEvent(new Event('change'));})()`); await wait(500);
await nav("/?scenario=ready#settings"); await until(`document.querySelectorAll("#notify-apps-list select").length > 0`);
check("per-app mute persists across a reload", (await ev(`document.querySelector('#notify-apps-list select').value`)) === "mute");
await ev(`document.getElementById("notify-test").click()`); await until(`/Sent/.test(document.getElementById("notify-test-note").textContent)`);
check("test notification reports it was sent", /Sent/.test(await txt("#notify-test-note")));

check("link rules list shows both sample rules", (await ev(`document.querySelectorAll("#links-rules-list li").length`)) === 2 && /github\.com/.test(await txt("#links-rules-list")));
await ev(`document.getElementById("links-host").value = "https://Example.org/path"; document.getElementById("links-form").requestSubmit()`);
await until(`document.querySelectorAll("#links-rules-list li").length === 3`);
check("adding a rule normalises the host and lists it", /example\.org/.test(await txt("#links-rules-list")) && !/path/.test(await txt("#links-rules-list")));
await ev(`document.getElementById("links-host").value = "not a host"; document.getElementById("links-form").requestSubmit()`); await wait(300);
check("a bad host is refused with a message", /Enter a site/.test(await txt("#links-msg")) && (await ev(`document.querySelectorAll("#links-rules-list li").length`)) === 3);
await ev(`document.querySelector('#links-rules-list button[data-i="0"]').click()`);
await until(`document.querySelectorAll("#links-rules-list li").length === 2`);
check("removing a rule works", !/github\.com/.test(await txt("#links-rules-list")));
await ev(`document.getElementById("links-m2w-toggle").click()`); await until(`document.getElementById("links-m2w-toggle").getAttribute("aria-checked") === "true"`);
check("Mac-to-Windows links switch turns on", (await txt("#links-m2w-state")) === "On");
await ev(`(()=>{const s=document.getElementById('links-default'); s.value='mac'; s.dispatchEvent(new Event('change'));})()`); await wait(400);
await nav("/?scenario=ready#settings"); await until(`document.getElementById("links-default").value === "mac"`);
check("default target persists", (await ev(`document.getElementById("links-default").value`)) === "mac");

proc.kill(); try { fs.rmSync(profile, { recursive: true, force: true }); } catch {}
const failed = results.filter((x) => !x).length; console.log(failed ? failed + " FAILED" : "all passed"); process.exit(failed ? 1 : 0);
