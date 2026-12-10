// Headless-browser launcher for tools/brand (renders the SVG artwork). The Chromium profile (~600 MB) lives in one
// per-run directory that is always removed: on normal end, on an exception, on Ctrl+C and on process exit.
import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

export const BROWSER = [process.env.BROWSER, "C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe", "C:/Program Files/Google/Chrome/Application/chrome.exe"].find((p) => p && fs.existsSync(p));

// A run killed hard (no exit handler) leaves its profile behind: sweep the ones older than an hour.
function sweepStale() {
  try {
    for (const n of fs.readdirSync(os.tmpdir())) {
      if (!/^wsm-(flows|shots|probe|brand)-/.test(n)) continue;
      const d = path.join(os.tmpdir(), n);
      try { if (Date.now() - fs.statSync(d).mtimeMs > 3600e3) fs.rmSync(d, { recursive: true, force: true }); } catch {}
    }
  } catch {}
}

export function launchBrowser(tag, port, extraArgs = []) {
  sweepStale();
  const profile = fs.mkdtempSync(path.join(os.tmpdir(), `wsm-${tag}-`));
  const proc = spawn(BROWSER, ["--headless=new", `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, "--no-first-run", ...extraArgs, "about:blank"], { stdio: "ignore" });
  let done = false;
  const cleanup = () => {
    if (done) return; done = true;
    try { if (proc.pid) spawnSync("taskkill", ["/PID", String(proc.pid), "/T", "/F"], { stdio: "ignore" }); } catch {}   // children hold files open
    for (let i = 0; i < 40; i++) {                       // the browser needs a moment to release its files
      try { fs.rmSync(profile, { recursive: true, force: true }); } catch {}
      if (!fs.existsSync(profile)) break;
      Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 250);
    }
  };
  process.on("exit", cleanup);
  for (const sig of ["SIGINT", "SIGTERM", "SIGHUP"]) process.on(sig, () => { cleanup(); process.exit(130); });
  process.on("uncaughtException", (e) => { console.error(e); cleanup(); process.exit(1); });
  process.on("unhandledRejection", (e) => { console.error(e); cleanup(); process.exit(1); });
  return { proc, profile, cleanup };
}
