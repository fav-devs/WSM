#!/usr/bin/env node
// Measures the two `wsm dev` topologies on one machine (Linux or macOS) with real Metro and the real Mac helper
// (src/wsm-guest/dev/wsm-dev.mjs), to put a number on what the sync hop costs. It is not `wsm dev bench`: that runs on the
// Windows PC with the Mac guest and measures the real thing (docs/wsm-dev.md, "Where Metro runs").
//
//   node tools/dev-bench/local-bench.mjs --project DIR [--runs 15] [--file App.js] [--debounce 20] [--port 8090]
//
//   direct: Metro watches DIR itself                                         (stands in for Metro on Windows)
//   synced: an editor-like write in DIR -> a recursive fs.watch -> debounce -> the helper's session protocol over a pipe
//           -> a copy of DIR -> Metro watching the copy                      (stands in for Metro in the Mac)
// Both measure from the write to Metro's hot update arriving at a client registered like the app (the helper's hmr-probe).
// DIR needs its node_modules installed. The copy is made beside DIR (node_modules hard-linked) and removed at the end.
import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import readline from 'node:readline';
import { fileURLToPath } from 'node:url';

const HELPER = fileURLToPath(new URL('../../src/wsm-guest/dev/wsm-dev.mjs', import.meta.url));
const args = Object.fromEntries(process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith('--') ? [...acc, [a.slice(2), all[i + 1]]] : acc), []));
const project = path.resolve(args.project || '.');
const runs = Number(args.runs || 15);
const file = args.file || 'App.js';
const debounce = Number(args.debounce || 20);
const basePort = Number(args.port || 8090);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const now = () => performance.timeOrigin + performance.now();

function lines(child, onLine) {
  readline.createInterface({ input: child.stdout }).on('line', onLine);
  child.stderr.on('data', () => {});
}
function waitFor(pred, ms, what) {
  return new Promise((resolve, reject) => {
    const t = setTimeout(() => reject(new Error(`timed out waiting for ${what}`)), ms);
    const tick = () => { const v = pred(); if (v) { clearTimeout(t); resolve(v); } else setTimeout(tick, 20); };
    tick();
  });
}

async function startMetro(dir, port) {
  const m = spawn(process.execPath, [HELPER, 'metro', '--dir', dir, '--port', String(port)], { stdio: ['pipe', 'pipe', 'pipe'] });
  let ready = false; let realPort = 0; let exit = '';
  lines(m, (l) => { if (l === 'READY') ready = true; else if (l.startsWith('PORT ')) realPort = Number(l.slice(5)); else if (l.startsWith('EXIT')) exit = l; });
  await waitFor(() => ready || exit, 180000, 'Metro');
  if (exit) throw new Error(`Metro: ${exit}`);
  return { proc: m, port: realPort };
}
async function startProbe(port) {
  const p = spawn(process.execPath, [HELPER, 'hmr-probe', '--url', `http://127.0.0.1:${port}`], { stdio: ['pipe', 'pipe', 'pipe'] });
  const state = { ready: false, updates: [], bundle: '' };
  lines(p, (l) => {
    if (l === 'READY') state.ready = true;
    else if (l.startsWith('U ')) state.updates.push(now());
    else if (l.startsWith('B ')) state.bundle = l;
  });
  await waitFor(() => state.ready, 300000, 'the HMR probe');
  return { proc: p, state };
}

// wsm.exe's sender, in miniature: watch, debounce, W frames, an S sync point.
function startSender(src, session) {
  const skip = (rel) => rel.split('/').some((s) => s === 'node_modules' || s === '.git' || s === '.expo') || rel.endsWith('.tmp');
  let pending = new Set(); let timer = null; let seq = 0;
  const flush = () => {
    timer = null;
    const batch = [...pending]; pending = new Set();
    for (const rel of batch) {
      const abs = path.join(src, rel);
      let st; try { st = fs.statSync(abs); } catch { session.stdin.write(`D ${rel}\n`); continue; }
      if (!st.isFile()) continue;
      const data = fs.readFileSync(abs);
      session.stdin.write(`W ${data.length} ${Math.floor(st.mtimeMs)} ${rel}\n`);
      session.stdin.write(data);
    }
    session.stdin.write(`S ${++seq}\n`);
  };
  const w = fs.watch(src, { recursive: true }, (_ev, name) => {
    if (!name) return;
    const rel = String(name).split(path.sep).join('/');
    if (skip(rel)) return;
    pending.add(rel);
    if (timer) clearTimeout(timer);
    timer = setTimeout(flush, debounce);
  });
  return w;
}

async function measure(label, editDir, metroPort) {
  const probe = await startProbe(metroPort);
  const target = path.join(editDir, file);
  const original = fs.readFileSync(target);
  const samples = [];
  try {
    for (let i = 0; i <= runs; i++) {
      const before = probe.state.updates.length;
      const t0 = now();
      fs.writeFileSync(target, Buffer.concat([original, Buffer.from(`\n// wsm dev bench ${label} ${i}\n`)]));
      try {
        await waitFor(() => probe.state.updates.length > before, 15000, 'a hot update');
        if (i > 0) samples.push(probe.state.updates[before] - t0);   // run 0 warms Metro's transform workers
      } catch (e) { console.error(`${label} run ${i}: ${e.message}`); }
      await sleep(700);
    }
  } finally {
    fs.writeFileSync(target, original);
    probe.proc.stdin.end();
  }
  return { samples, bundle: probe.state.bundle };
}

const stats = (v) => {
  const s = [...v].sort((a, b) => a - b);
  const q = (p) => { const i = p * (s.length - 1); const lo = Math.floor(i); const hi = Math.min(lo + 1, s.length - 1); return s[lo] + (s[hi] - s[lo]) * (i - lo); };
  return { n: s.length, min: s[0], median: q(0.5), p90: q(0.9), max: s[s.length - 1] };
};
const fmt = (x) => x.toFixed(1).padStart(7);

async function main() {
  if (!fs.existsSync(path.join(project, 'node_modules'))) throw new Error(`${project} has no node_modules`);
  const copy = `${project}.wsmdev-copy`;
  fs.rmSync(copy, { recursive: true, force: true });
  fs.mkdirSync(copy);
  spawnSync('cp', ['-al', path.join(project, 'node_modules'), path.join(copy, 'node_modules')]);
  const results = {};
  try {
    // direct
    let metro = await startMetro(project, basePort);
    results.direct = await measure('direct', project, metro.port);
    metro.proc.stdin.end(); await sleep(1500);

    // synced: the helper session fills the copy from a listing, as wsm.exe does at start, then follows the watcher.
    const session = spawn(process.execPath, [HELPER, 'session', '--name', 'bench', '--dir', copy], { stdio: ['pipe', 'pipe', 'pipe'] });
    const syncs = []; let need = null; const needList = []; let inList = 0; let listKind = '';
    lines(session, (l) => {
      if (inList > 0) { if (listKind === 'N') needList.push(l); inList--; if (inList === 0 && listKind === 'N') need = needList; return; }
      if (/^[NX] \d+$/.test(l)) { listKind = l[0]; inList = Number(l.slice(2)); if (listKind === 'N' && inList === 0) need = []; }
      else if (l.startsWith('S ')) syncs.push(l);
    });
    for (const r of ['node_modules', '.git', '.expo']) session.stdin.write(`I seg ${r}\n`);
    const files = [];
    const visit = (d, rel) => {
      for (const e of fs.readdirSync(d, { withFileTypes: true })) {
        const r = rel ? `${rel}/${e.name}` : e.name;
        if (['node_modules', '.git', '.expo'].includes(e.name)) continue;
        if (e.isDirectory()) visit(path.join(d, e.name), r);
        else if (e.isFile()) { const st = fs.statSync(path.join(d, e.name)); files.push({ r, size: st.size, mtime: Math.floor(st.mtimeMs) }); }
      }
    };
    visit(project, '');
    const t0 = now();
    session.stdin.write(`L ${files.length}\n${files.map((f) => `${f.size} ${f.mtime} ${f.r}`).join('\n')}\n`);
    await waitFor(() => need, 30000, 'the need list');
    for (const rel of need) { const data = fs.readFileSync(path.join(project, rel)); const st = fs.statSync(path.join(project, rel)); session.stdin.write(`W ${data.length} ${Math.floor(st.mtimeMs)} ${rel}\n`); session.stdin.write(data); }
    session.stdin.write('S 0\n');
    await waitFor(() => syncs.length > 0, 30000, 'the first sync');
    results.initialSync = { files: need.length, ms: now() - t0 };
    const watcher = startSender(project, session);
    metro = await startMetro(copy, basePort + 1);
    results.synced = await measure('synced', project, metro.port);
    watcher.close(); metro.proc.stdin.end(); session.stdin.end(); await sleep(1500);
  } finally {
    fs.rmSync(copy, { recursive: true, force: true });
  }
  console.log(`node ${process.version}, ${process.platform}, ${runs} runs each (after one warm-up), debounce ${debounce} ms, file ${file}`);
  console.log(`initial sync: ${results.initialSync.files} files in ${results.initialSync.ms.toFixed(0)} ms`);
  console.log('topology          n     min  median     p90     max   (ms, file write -> hot update at the client)');
  for (const k of ['direct', 'synced']) {
    const s = stats(results[k].samples);
    console.log(`${k.padEnd(14)} ${String(s.n).padStart(4)} ${fmt(s.min)} ${fmt(s.median)} ${fmt(s.p90)} ${fmt(s.max)}`);
  }
  console.log(`full bundle (probe's first GET): direct ${results.direct.bundle}, synced ${results.synced.bundle}  (B <status> <bytes> <ms>)`);
  console.log(JSON.stringify({ direct: results.direct.samples, synced: results.synced.samples }));
}
main().then(() => process.exit(0), (e) => { console.error(e.stack || e); process.exit(1); });
