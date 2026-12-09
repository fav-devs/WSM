// Snapshots & backups behaviour checks against the mock: node tools/ui-mock/flows-snapshots.mjs   (mock must be running)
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
// Snapshots & backups: create, restore (confirm + progress), delete, space block, running Mac asks to shut down, clone
await nav("/?scenario=snapshots#snapshots");
await until(`document.querySelectorAll("#snap-list .snap-item").length === 3`);
check("restore point list shows name, kind and size", (await ev(`document.querySelectorAll("#snap-list .snap-item").length`)) === 3 && /Xcode installed/.test(await txt("#snap-list")) && /Before WSM update/.test(await txt("#snap-list")) && /since/.test(await txt("#snap-list")));
check("space meter and note render", /48\.1 GB/.test(await txt("#snap-space-note")) && /25\.0 GB is free/.test(await txt("#snap-space-note")));
await ev(`document.getElementById("snap-name").value = "My point"`);
await clickBtn("Create restore point"); await until(`document.getElementById("confirm").open`);
check("create asks first", (await txt("#confirm-title")).startsWith("Create a restore point"));
await ev(`document.getElementById("confirm-ok").click()`);
await until(`/My point/.test(document.getElementById("snap-list").textContent)`, 12000);
check("created point appears in the list", /My point/.test(await txt("#snap-list")) && (await ev(`document.querySelectorAll("#snap-list .snap-item").length`)) === 4);
await ev(`[...document.querySelectorAll("#snap-list .snap-item")].find(r=>/Xcode installed/.test(r.textContent)).querySelector("button").click()`); await until(`document.getElementById("confirm").open`);
check("restore warns that changes since will be lost", (await txt("#confirm-title")) === "Restore this restore point?" && /Changes since/.test(await txt("#confirm-text")) && /Before restore/.test(await txt("#confirm-text")));
await ev(`document.getElementById("confirm-ok").click()`);
await until(`!document.getElementById("snap-job-row").hidden`, 4000);
check("restore shows progress while it runs", (await ev(`!document.getElementById("snap-job-row").hidden`)) === true && /Restoring/.test(await txt("#snap-job-title")));
await until(`/Before restore/.test(document.getElementById("snap-list").textContent)`, 12000);
check("a safety point was added and the job finished", /Before restore/.test(await txt("#snap-list")));
await ev(`[...document.querySelectorAll("#snap-list .snap-item")].find(r=>/My point/.test(r.textContent)).querySelectorAll("button")[3].click()`); await until(`document.getElementById("confirm").open`);
await ev(`document.getElementById("confirm-ok").click()`);
await until(`!/My point/.test(document.getElementById("snap-list").textContent)`, 12000);
check("delete removes the point", !/My point/.test(await txt("#snap-list")));
await ev(`document.getElementById("snap-clone-name").value = "Beta test"`);
await clickBtn("Clone"); await until(`document.getElementById("confirm").open`);
await ev(`document.getElementById("confirm-ok").click()`);
await until(`/Cloning/.test(document.getElementById("snap-job-title").textContent)`, 4000);
check("clone shows a progress percent", /%/.test(await txt("#snap-job-text")));
await until(`/Beta test/.test(document.getElementById("snap-vms").textContent)`, 20000);
check("clone appears in the Macs list", /Beta test/.test(await txt("#snap-vms")));
await nav("/?scenario=snapshots-lowspace#snapshots");
await until(`!document.getElementById("snap-blocked-row").hidden`);
check("low space blocks create and clone with the reason", (await ev(`document.getElementById("snap-create").disabled && document.getElementById("snap-clone").disabled`)) === true && /Only 7168 MB is free/.test(await txt("#snap-blocked-text")));
await nav("/?scenario=snapshots-running#snapshots");
await until(`document.querySelectorAll("#snap-list .snap-item").length === 3`);
await clickBtn("Create restore point"); await until(`document.getElementById("confirm").open`);
check("running Mac: the confirm says it is shut down first", /shuts it down cleanly/.test(await txt("#confirm-text")));
await ev(`document.getElementById("confirm-cancel").click()`);

// Backups outside the PC: export needs a folder, asks first, runs as a job; import makes a new Mac
await nav("/?scenario=snapshots#snapshots");
await until(`document.querySelectorAll("#snap-list .snap-item").length === 3`);
const exportBtn = `[...document.querySelectorAll("#snap-list .snap-item")].find(r=>/Xcode installed/.test(r.textContent)).querySelectorAll("button")[2]`;
check("each restore point has an Export button", (await ev(`${exportBtn}.textContent`)) === "Export");
await ev(`${exportBtn}.click()`); await wait(400);
check("export without a folder asks for one (no dialog)", !(await ev(`document.getElementById("confirm").open`)));
await ev(`document.getElementById("snap-bk-dir").value = "E:/WSM backups"`);
await ev(`${exportBtn}.click()`); await until(`document.getElementById("confirm").open`);
check("export confirms with the folder and the reuse note", /E:\/WSM backups/.test(await txt("#confirm-text")) && /reused/.test(await txt("#confirm-text")));
await ev(`document.getElementById("confirm-ok").click()`);
await until(`document.getElementById("snap-job-row").hidden === false`, 4000);
check("export shows job progress", (await ev(`document.getElementById("snap-job-row").hidden`)) === false);
await until(`document.getElementById("snap-job-row").hidden`, 12000);
await ev(`document.getElementById("snap-imp-dir").value = "E:/WSM backups/wsm-backup-0001-xcode"`);
await clickBtn("Import"); await until(`document.getElementById("confirm").open`);
check("import confirms and mentions the checksum check", /checksum/.test(await txt("#confirm-text")));
await ev(`document.getElementById("confirm-ok").click()`);
await until(`/Imported backup/.test(document.getElementById("snap-vms").textContent)`, 14000);
check("imported Mac appears in the Macs list", /Imported backup/.test(await txt("#snap-vms")));

ws.close(); proc.kill(); try { fs.rmSync(profile, { recursive: true, force: true }); } catch {}
console.log(results.every(Boolean) ? "ALL PASS" : "FAILURES: " + results.filter((r) => !r).length);
process.exit(results.every(Boolean) ? 0 : 1);
