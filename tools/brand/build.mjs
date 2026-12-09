// Brand tooling (development only). Needs Edge or Chrome.
//   node tools/brand/build.mjs candidates   -> docs/media/logo-candidates.png
//   node tools/brand/build.mjs icons        -> assets/brand/*.png, wsm.ico, tray, manager favicon and wsm.png, docs/media/logo.png
import { spawn } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { pathToFileURL } from "node:url";

const root = path.resolve(path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1")), "../..");
const BROWSER = ["C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe", "C:/Program Files/Google/Chrome/Application/chrome.exe"].find((p) => fs.existsSync(p));

async function withPage(fn) {
  const port = 9100 + Math.floor(Math.random() * 300);
  const profile = fs.mkdtempSync(path.join(os.tmpdir(), "wsm-brand-"));
  const proc = spawn(BROWSER, ["--headless=new", `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, "--no-first-run", "--allow-file-access-from-files", "about:blank"], { stdio: "ignore" });
  let targets; for (let i = 0; i < 50; i++) { try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.length) break; } catch {} await new Promise((r) => setTimeout(r, 200)); }
  const ws = new WebSocket(targets.find((t) => t.type === "page").webSocketDebuggerUrl); await new Promise((r) => (ws.onopen = r));
  let id = 0; const pending = new Map();
  ws.onmessage = (m) => { const d = JSON.parse(m.data); if (d.id && pending.has(d.id)) { pending.get(d.id)(d); pending.delete(d.id); } };
  const send = (method, params = {}) => new Promise((res) => { const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params })); });
  try { return await fn(send); } finally { ws.close(); proc.kill(); try { fs.rmSync(profile, { recursive: true, force: true }); } catch {} }
}
const wait = (ms) => new Promise((r) => setTimeout(r, ms));

// Renders an HTML file (opaque) to a PNG.
export async function pagePng(html, out, w, h) {
  await withPage(async (send) => {
    await send("Page.enable");
    await send("Emulation.setDeviceMetricsOverride", { width: w, height: h, deviceScaleFactor: 1, mobile: false });
    await send("Page.navigate", { url: pathToFileURL(html).href }); await wait(1500);
    const shot = await send("Page.captureScreenshot", { format: "png", captureBeyondViewport: true });
    fs.writeFileSync(out, Buffer.from(shot.result.data, "base64"));
  });
}
// Renders an SVG to transparent PNGs of the given sizes. Each size is rasterised from the vector, not downscaled.
export async function svgPngs(svgPath, sizes) {
  const svg = fs.readFileSync(svgPath, "utf8");
  const out = {};
  await withPage(async (send) => {
    await send("Page.enable");
    await send("Emulation.setDefaultBackgroundColorOverride", { color: { r: 0, g: 0, b: 0, a: 0 } });
    for (const s of sizes) {
      await send("Emulation.setDeviceMetricsOverride", { width: s, height: s, deviceScaleFactor: 1, mobile: false });
      const html = `<!doctype html><style>html,body{margin:0;background:transparent}svg{display:block;width:${s}px;height:${s}px}</style>${svg}`;
      await send("Page.navigate", { url: "data:text/html;base64," + Buffer.from(html).toString("base64") }); await wait(250);
      const shot = await send("Page.captureScreenshot", { format: "png", clip: { x: 0, y: 0, width: s, height: s, scale: 1 }, fromSurface: true });
      out[s] = Buffer.from(shot.result.data, "base64");
    }
  });
  return out;
}
// ICO with PNG-compressed entries (Windows Vista and later).
export function packIco(pngs) {
  const sizes = Object.keys(pngs).map(Number).sort((a, b) => a - b);
  const head = Buffer.alloc(6); head.writeUInt16LE(0, 0); head.writeUInt16LE(1, 2); head.writeUInt16LE(sizes.length, 4);
  let offset = 6 + 16 * sizes.length; const dir = [], data = [];
  for (const s of sizes) {
    const b = pngs[s]; const e = Buffer.alloc(16);
    e.writeUInt8(s >= 256 ? 0 : s, 0); e.writeUInt8(s >= 256 ? 0 : s, 1); e.writeUInt8(0, 2); e.writeUInt8(0, 3);
    e.writeUInt16LE(1, 4); e.writeUInt16LE(32, 6); e.writeUInt32LE(b.length, 8); e.writeUInt32LE(offset, 12);
    dir.push(e); data.push(b); offset += b.length;
  }
  return Buffer.concat([head, ...dir, ...data]);
}

const cmd = process.argv[2];
if (cmd === "candidates") {
  await pagePng(path.join(root, "tools/brand/candidates.html"), path.join(root, "docs/media/logo-candidates.png"), 1500, 1020);
  console.log("wrote docs/media/logo-candidates.png");
} else if (cmd === "icons") {
  const master = path.join(root, "assets/brand/wsm-logo.svg");
  const tray = path.join(root, "assets/brand/wsm-tray.svg");
  const sizes = [16, 24, 32, 48, 64, 128, 256, 512, 1024];
  const pngs = await svgPngs(master, sizes);
  for (const s of sizes) fs.writeFileSync(path.join(root, `assets/brand/wsm-${s}.png`), pngs[s]);
  // Small sizes use the simplified tray artwork so they hold up at 16 and 20 px.
  const small = await svgPngs(tray, [16, 20, 24, 32, 40]);
  for (const s of [16, 20, 24, 32, 40]) fs.writeFileSync(path.join(root, `assets/brand/wsm-tray-${s}.png`), small[s]);
  const ico = packIco({ 16: small[16], 24: small[24], 32: small[32], 48: pngs[48], 64: pngs[64], 128: pngs[128], 256: pngs[256] });
  fs.writeFileSync(path.join(root, "assets/brand/wsm.ico"), ico);
  fs.copyFileSync(pngs[256] && path.join(root, "assets/brand/wsm-256.png"), path.join(root, "src/wsm-manager/wsm.png"));
  fs.copyFileSync(master, path.join(root, "src/wsm-manager/favicon.svg"));
  fs.copyFileSync(path.join(root, "assets/brand/wsm-256.png"), path.join(root, "assets/branding/wsm-icon.png"));
  fs.copyFileSync(path.join(root, "assets/brand/wsm-512.png"), path.join(root, "docs/media/logo.png"));
  console.log("icons written", ico.length, "bytes");
}
