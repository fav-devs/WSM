// Screenshot driver for the mock harness: node tools/ui-mock/shots.mjs [outDir] [filter]
// Needs the mock running (node tools/ui-mock/server.mjs) and Edge or Chrome installed.
import { launchBrowser } from "./browser.mjs";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const BASE = process.env.MOCK || "http://127.0.0.1:17500";
const OUT = process.argv[2] || "docs/media/ui-redesign";
const FILTER = process.argv[3] || "";
const SIZES = process.env.SIZES ? process.env.SIZES.split(",") : ["1400x900"];
const SCHEMES = process.env.SCHEMES ? process.env.SCHEMES.split(",") : ["light", "dark"];
const EXTRA = process.env.EMU ? JSON.parse(process.env.EMU) : []; // e.g. [{"name":"forced-colors","value":"active"}]


// In-page audit: text contrast (WCAG), horizontal overflow, unnamed controls, missing alt.
const AUDIT = `(() => {
  const out = [];
  const parse = (c) => { const m = c.match(/[\d.]+/g).map(Number); return { r: m[0], g: m[1], b: m[2], a: m.length > 3 ? m[3] : 1 }; };
  const over = (f, b) => ({ r: f.r * f.a + b.r * (1 - f.a), g: f.g * f.a + b.g * (1 - f.a), b: f.b * f.a + b.b * (1 - f.a), a: 1 });
  const lum = (c) => { const f = (v) => { v /= 255; return v <= .03928 ? v / 12.92 : Math.pow((v + .055) / 1.055, 2.4); }; return .2126 * f(c.r) + .7152 * f(c.g) + .0722 * f(c.b); };
  const bgOf = (el) => { const chain = []; for (let e = el; e; e = e.parentElement) { const c = parse(getComputedStyle(e).backgroundColor); if (c.a > 0) { chain.push(c); if (c.a === 1) break; } } let base = { r: 255, g: 255, b: 255, a: 1 }; if (matchMedia("(prefers-color-scheme: dark)").matches && !chain.some((c) => c.a === 1)) base = { r: 16, g: 18, b: 25, a: 1 }; for (const c of chain.reverse()) base = over(c, base); return base; };
  const seen = new Set();
  const walker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
  for (let n; (n = walker.nextNode());) {
    const t = n.textContent.trim(); const el = n.parentElement;
    if (!t || seen.has(el) || /SCRIPT|STYLE/.test(el.tagName)) continue; seen.add(el);
    const r = el.getBoundingClientRect(); if (!r.width || !r.height) continue;
    const cs = getComputedStyle(el); if (cs.visibility === "hidden" || el.closest("[hidden]") || el.closest("dialog:not([open])")) continue;
    if (el.closest(":disabled")) continue;
    const fg0 = parse(cs.color); const bg = bgOf(el); const fg = over({ ...fg0, a: fg0.a * (parseFloat(cs.opacity) || 1) }, bg);
    const L1 = lum(fg), L2 = lum(bg); const ratio = (Math.max(L1, L2) + .05) / (Math.min(L1, L2) + .05);
    const size = parseFloat(cs.fontSize), bold = parseInt(cs.fontWeight) >= 700; const large = size >= 24 || (size >= 18.66 && bold);
    if (ratio < (large ? 3 : 4.5)) out.push("contrast " + ratio.toFixed(2) + " " + JSON.stringify(t.slice(0, 40)) + " <" + el.tagName.toLowerCase() + "." + el.className + ">");
  }
  const de = document.documentElement; if (de.scrollWidth > de.clientWidth + 1) out.push("horizontal overflow " + de.scrollWidth + ">" + de.clientWidth);
  document.querySelectorAll("button, a[href], select, input").forEach((e) => { if (e.closest("[hidden]") || !e.getBoundingClientRect().width) return; const name = (e.getAttribute("aria-label") || e.textContent || "").trim() || (e.labels && e.labels[0] && e.labels[0].textContent.trim()) || e.getAttribute("aria-labelledby") || e.title; if (!name) out.push("unnamed control " + e.outerHTML.slice(0, 80)); });
  document.querySelectorAll("img:not([alt])").forEach((e) => out.push("img without alt " + e.src));
  const h = [...document.querySelectorAll("h1")].filter((e) => e.getBoundingClientRect().width); if (h.length !== 1) out.push("h1 count " + h.length);
  return out;
})()`;

const click = (sel) => `document.querySelector(${JSON.stringify(sel)}).click()`;
const clickText = (sel, t) => `[...document.querySelectorAll(${JSON.stringify(sel)})].find(e=>e.textContent.trim().startsWith(${JSON.stringify(t)})).click()`;

// name, url, actions[] (JS strings, each followed by a short wait)
export const SCREENS = [
  ["library-ready", "/?scenario=ready", []],
  ["library-empty", "/?scenario=ready-empty", []],
  ["library-installing-app", "/?scenario=app-installing", []],
  ["library-resting", "/?scenario=paused", []],
  ["library-shut-down", "/?scenario=stopped", []],
  ["library-crashed", "/?scenario=crashed", []],
  ["library-offline", "/?scenario=offline", []],
  ["library-system-apps", "/?scenario=ready", [click(".system-folder")]],
  ["library-menu", "/?scenario=ready", [`document.querySelector('.tile[data-id="com.apple.dt.Xcode"]').dispatchEvent(new MouseEvent("contextmenu",{bubbles:true,clientX:560,clientY:260}))`]],
  ["desktop-page", "/?scenario=ready#desktop", []],
  ["desktop-page-open", "/?scenario=desktop#desktop", []],
  ["desktop-unavailable", "/?scenario=no-desktop#desktop", []],
  ["performance", "/?scenario=ready#performance", [`document.getElementById("main").scrollTop=0`]],
  ["running", "/?scenario=ready#running", []],
  ["running-mac-off", "/?scenario=stopped#running", []],
  ["settings-guest-tools", "/?scenario=ready#settings", [`document.querySelector("#guest-note").scrollIntoView({block:"center"})`]],
  ["shell-files-running", "/?scenario=ready&files=1#files", []],
  ["shell-files-stopped", "/?scenario=ready#files", []],
  ["shell-files-mac-off", "/?scenario=stopped#files", []],
  ["shell-developer-full", "/?scenario=ready&dev=full#developer", []],
  ["shell-developer-clt", "/?scenario=ready&dev=clt#developer", []],
  ["shell-developer-mac-off", "/?scenario=stopped&dev=full#developer", []],
  ["shell-clipboard", "/?scenario=ready&clip=1#settings", [`document.querySelector("#clip-note").scrollIntoView({block:"center"})`]],
  ["files", "/?scenario=ready#files", []],
  ["developer", "/?scenario=ready#developer", []],
  ["snapshots", "/?scenario=ready#snapshots", []],
  ["snapshots-backups", "/?scenario=snapshots#snapshots", [`document.querySelector("#snap-bk-dir").scrollIntoView({block:"center"})`, `document.getElementById("snap-bk-dir").value="E:/WSM backups"`]],
  ["palette", "/?scenario=ready", [click("#open-palette")]],
  ["palette-search", "/?scenario=ready", [click("#open-palette"), `(()=>{const i=document.getElementById("pal-input");i.value="des";i.dispatchEvent(new Event("input"))})()`]],
  ["performance-profiles-on", "/?scenario=profiles#performance", [`document.querySelector("#g-profiles").scrollIntoView()`]],
  ["library-profile-restart-dialog", "/?scenario=profiles", [click("#open-desktop")]],
  ["settings", "/?scenario=ready#settings", []],
  ["settings-shortcuts", "/?scenario=ready#settings", [`document.querySelector("#hotkeys-group").scrollIntoView({block:"center"})`]],
  ["settings-integration", "/?scenario=ready#settings", [`document.querySelector("#shell-group").scrollIntoView({block:"center"})`]],
  ["settings-password", "/?scenario=ready#settings", [click("#change-runtime-password"), `document.querySelector("#password-change-form").scrollIntoView({block:"center"})`]],
  ["page-snapshots", "/?scenario=snapshots#snapshots", [`document.querySelector("#snap-group").scrollIntoView({block:"start"})`]],
  ["page-snapshots-restore-confirm", "/?scenario=snapshots#snapshots", [`document.querySelector("#snap-group").scrollIntoView({block:"start"})`, `[...document.querySelectorAll("#snap-list .snap-item")].find(r=>/Xcode installed/.test(r.textContent)).querySelector("button").click()`]],
  ["page-snapshots-restoring", "/?scenario=snapshots&speed=0.2#snapshots", [`document.querySelector("#snap-group").scrollIntoView({block:"start"})`, `[...document.querySelectorAll("#snap-list .snap-item")].find(r=>/Xcode installed/.test(r.textContent)).querySelector("button").click()`, `document.getElementById("confirm-ok").click()`]],
  ["page-snapshots-lowspace", "/?scenario=snapshots-lowspace#snapshots", [`document.querySelector("#snap-group").scrollIntoView({block:"start"})`]],
  ["page-snapshots-running", "/?scenario=snapshots-running#snapshots", [`document.querySelector("#snap-group").scrollIntoView({block:"start"})`, click("#snap-create")]],
  ["library-desktop-open", "/?scenario=desktop", []],
  ["library-no-desktop-api", "/?scenario=no-desktop", []],
  ["settings-profiles-off", "/?scenario=ready#settings", [`document.querySelector("#g-profiles").scrollIntoView()`]],
  ["settings-profiles-on", "/?scenario=profiles#settings", [`document.querySelector("#g-profiles").scrollIntoView()`]],
  ["library-profile-restart-dialog", "/?scenario=profiles", [click("#open-desktop")]],
  ["settings-desktop", "/?scenario=ready#settings", [`document.querySelector("#g-desktop").scrollIntoView()`]],
  ["settings-desktop-unavailable", "/?scenario=no-desktop#settings", [`document.querySelector("#g-desktop").scrollIntoView()`]],
  ["network-nat", "/?scenario=ready&fwd=1#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-nat-off", "/?scenario=stopped#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-bridged-needs-npcap", "/?scenario=ready&net=bridged#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-bridged-choose-adapter", "/?scenario=ready&net=bridged&adapter=none&npcap=1#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-bridged-restart", "/?scenario=ready&net=bridged&npcap=1&applied=nat#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-bridged-active", "/?scenario=ready&net=bridged&npcap=1&fwd=1#network", [`document.querySelector("#g-net-mode").scrollIntoView()`]],
  ["network-test-ok", "/?scenario=ready&net=bridged&npcap=1#network", [`document.querySelector("#g-net-mode").scrollIntoView()`, click("#net-test"), `document.querySelector("#net-checks").scrollIntoView({block:"center"})`]],
  ["network-test-fail", "/?scenario=ready&netfail=1#network", [`document.querySelector("#g-net-mode").scrollIntoView()`, click("#net-test"), `document.querySelector("#net-checks").scrollIntoView({block:"center"})`]],
  ["settings-notifications", "/?scenario=ready#settings", [`document.querySelector("#notify-group").scrollIntoView({block:"start"})`]],
  ["settings-links", "/?scenario=ready#settings", [`document.querySelector("#links-group").scrollIntoView({block:"start"})`]],
  ["settings-lower", "/?scenario=ready#settings", [`document.querySelector("#main").scrollTop = 9999`]],
  ["setup-1-welcome", "/setup?scenario=fresh", []],
  ["setup-2-resources", "/setup?scenario=fresh", [clickText("#cmdbar .btn", "Continue")]],
  ["setup-3-review", "/setup?scenario=fresh", [clickText("#cmdbar .btn", "Continue"), clickText("#cmdbar .btn", "Continue")]],
  ["setup-3-review-warnings", "/setup?scenario=fresh&plan=hdd,lowspace,whpx,arm", [clickText("#cmdbar .btn", "Continue"), clickText("#cmdbar .btn", "Continue")]],
  ["setup-4-installing-download", "/setup?scenario=installing&p=22", []],
  ["setup-4-installing-os", "/setup?scenario=installing&p=71", []],
  ["setup-5-success", "/setup?scenario=setup-done", [`location.hash="#done"; location.reload()`]],
  ["setup-failed", "/setup?scenario=setup-failed", []],
  ["setup-daemon-offline", "/setup?scenario=offline", []],
];

async function main() {
  const port = 9300 + Math.floor(Math.random() * 500);
  const { proc, cleanup } = launchBrowser("shots", port, ["--hide-scrollbars"]);
  let targets;
  for (let i = 0; i < 50; i++) { try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.length) break; } catch {} await new Promise((r) => setTimeout(r, 200)); }
  const ws = new WebSocket(targets.find((t) => t.type === "page").webSocketDebuggerUrl);
  await new Promise((r) => (ws.onopen = r));
  let id = 0; const pending = new Map();
  ws.onmessage = (m) => { const d = JSON.parse(m.data); if (d.id && pending.has(d.id)) { pending.get(d.id)(d); pending.delete(d.id); } };
  const send = (method, params = {}) => new Promise((res) => { const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params })); });
  const ev = async (expr) => (await send("Runtime.evaluate", { expression: expr, awaitPromise: true, returnByValue: true })).result?.result?.value;
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));
  fs.mkdirSync(OUT, { recursive: true });
  await send("Page.enable");
  for (const size of SIZES) {
    const [w, h] = size.split("x").map(Number);
    for (const scheme of SCHEMES) {
      await send("Emulation.setDeviceMetricsOverride", { width: w, height: h, deviceScaleFactor: Number(process.env.DPR || 1), mobile: false });
      await send("Emulation.setEmulatedMedia", { features: [{ name: "prefers-color-scheme", value: scheme }, ...EXTRA] });
      for (const [name, url, actions] of SCREENS) {
        if (FILTER && !name.includes(FILTER)) continue;
        await send("Page.navigate", { url: BASE + "/mock-blank" }); await wait(100);
        await send("Page.navigate", { url: BASE + url }); await wait(1600);
        for (const a of actions) { await ev(a); await wait(500); }
        if (name.includes("success")) await wait(600);
        if (process.env.AUDIT) { const f = await ev(AUDIT); console.log(`[audit ${name} ${size} ${scheme}]`, f && f.length ? "\n  " + f.join("\n  ") : "ok"); if (process.env.AUDIT === "only") continue; }
        const shot = await send("Page.captureScreenshot", { format: "png" });
        const file = path.join(OUT, `${name}${SIZES.length > 1 ? "-" + size : ""}-${scheme}.png`);
        fs.writeFileSync(file, Buffer.from(shot.result.data, "base64"));
        console.log("wrote", file);
      }
    }
  }
  ws.close(); cleanup();
}
if (import.meta.url === `file:///${process.argv[1].replace(/\\/g, "/")}`) main();
export { main };
