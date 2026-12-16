#!/usr/bin/env node
// The Mac side of `wsm dev` (docs/wsm-dev.md). Part of the guest payload (docs/guest-bundle.md): wsm.exe runs it as
// `~/bin/wsmg dev <command>` over its own ssh connection, and wsmg finds Node. Node 22 or newer (macbuild's own
// requirement); no dependencies. Every decision that is not plain I/O is an exported function, tested in
// tests/dev/wsm-dev.test.mjs.
//
//   wsmg dev session --name N [--dir D]   sync receiver and control channel on stdin/stdout (the protocol below)
//   wsmg dev metro --name N [--dir D] --port P   Expo's dev server in the Mac; stops when stdin closes
//   wsmg dev hmr-probe --url URL          for `wsm dev bench`: one line per hot update Metro sends
//   wsmg dev probe --name N [--dir D] [--profile P] [--simulator S]   the same answer as the session's probe, once
//   wsmg dev version                      VERSION below
//
// Nothing here polls: it pushes. The app's state is pushed when it changes (the session waits on the app's process with
// `caffeinate -w`, a kernel exit notification), a build's log is followed with `tail -F`, and Metro's readiness is checked
// when Metro prints something. Every long-running piece ends when its stdin closes.
//
// Session protocol (stdin, binary-safe; every reply is one line on stdout):
//   I <kind> <value>              an ignore rule (kind: seg, path, suffix, prefix; "I clear" drops them). Sent first.
//   L <n> + n lines "<size> <mtime_ms> <path>"   the Windows tree -> "N <k>" + k paths to send, "X <m>" + m Mac-only paths
//   W <len> <mtime_ms> <path> + len bytes          write a file (atomically: temp file, then rename)
//   D <path>                      remove a file or folder
//   S <seq>                       -> "S <seq> <files> <bytes> <ms>": everything before it is on disk
//   C <id> <verb> <json>          -> "R <id> <json>" (and "O <id> <text>" lines while a build runs)
//   pushed, belonging to no request: "E <text>" (an error), "A running <pid>" / "A stopped" (the app, after an open)
// Paths are relative to the project folder, '/'-separated UTF-8, and never contain "..", "." or a leading "/".
import { spawn, spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { StringDecoder } from 'node:string_decoder';
import { fileURLToPath, pathToFileURL } from 'node:url';

export const VERSION = 2;

// ------------------------------------------------------------------ small helpers

export function home(env = process.env) { return env.HOME || os.homedir(); }
export function expandHome(p, env = process.env) {
  if (p === '~') return home(env);
  if (p.startsWith('~/')) return path.join(home(env), p.slice(2));
  return p;
}
export function stateDir(env = process.env) { return path.join(home(env), '.local', 'share', 'wsm', 'dev'); }
function readText(file) { try { return fs.readFileSync(file, 'utf8'); } catch { return null; } }
function readJSON(file) { const t = readText(file); if (t == null) return null; try { return JSON.parse(t); } catch { return null; } }
function isFile(p) { try { return fs.statSync(p).isFile(); } catch { return false; } }
function isDir(p) { try { return fs.statSync(p).isDirectory(); } catch { return false; } }
function run(cmd, args, opts = {}) {
  const r = spawnSync(cmd, args, { encoding: 'utf8', timeout: opts.timeout ?? 60000, env: opts.env ?? process.env, cwd: opts.cwd, input: opts.input });
  return { code: r.status ?? (r.error ? 127 : 1), out: r.stdout || '', err: r.stderr || (r.error ? String(r.error.message) : '') };
}
function which(cmd, env = process.env) {
  for (const dir of (env.PATH || '').split(':')) {
    if (!dir) continue;
    const p = path.join(dir, cmd);
    try { fs.accessSync(p, fs.constants.X_OK); if (isFile(p)) return p; } catch { /* next */ }
  }
  return '';
}

// A project name: what macbuild accepts (it ends up in file names and URLs).
export function validName(name) { return typeof name === 'string' && /^[A-Za-z0-9][A-Za-z0-9._-]*$/.test(name); }

// A relative path from Windows: never outside the project folder.
export function safeRel(rel) {
  if (typeof rel !== 'string' || rel.length === 0 || rel.length > 4096) return false;
  if (rel.startsWith('/') || rel.includes('\\') || rel.includes('\0')) return false;
  return rel.split('/').every((s) => s !== '' && s !== '.' && s !== '..');
}

// ------------------------------------------------------------------ ignore rules (sent by wsm.exe, which owns them)

export class Rules {
  constructor() { this.seg = new Set(); this.path = []; this.suffix = []; this.prefix = []; }
  add(kind, value) {
    if (!value) return false;
    if (kind === 'seg') this.seg.add(value);
    else if (kind === 'path') this.path.push(value.replace(/\/+$/, ''));
    else if (kind === 'suffix') this.suffix.push(value);
    else if (kind === 'prefix') this.prefix.push(value);
    else return false;
    return true;
  }
  ignored(rel) {
    const parts = rel.split('/');
    for (const p of parts) if (this.seg.has(p)) return true;
    for (const p of this.path) if (rel === p || rel.startsWith(`${p}/`)) return true;
    const base = parts[parts.length - 1];
    for (const s of this.suffix) if (base.endsWith(s)) return true;
    for (const s of this.prefix) if (base.startsWith(s)) return true;
    return false;
  }
}

// Every file under dir that the rules keep: rel -> {size, mtime (ms, floored)}. Symlinks and special files are skipped.
export function walk(dir, rules) {
  const out = new Map();
  const visit = (abs, rel) => {
    let entries;
    try { entries = fs.readdirSync(abs, { withFileTypes: true }); } catch { return; }
    for (const e of entries) {
      const r = rel ? `${rel}/${e.name}` : e.name;
      if (rules.ignored(r) || e.name.includes('\n')) continue;
      const a = path.join(abs, e.name);
      if (e.isDirectory()) visit(a, r);
      else if (e.isFile()) {
        try { const st = fs.statSync(a); out.set(r, { size: st.size, mtime: Math.floor(st.mtimeMs) }); } catch { /* gone */ }
      }
    }
  };
  visit(dir, '');
  return out;
}

// What the Mac copy needs from a Windows listing, and what only the Mac copy has.
export function diffTree(windows, mac) {
  const need = [];
  const stale = [];
  for (const [rel, w] of windows) {
    const m = mac.get(rel);
    if (!m || m.size !== w.size || Math.abs(m.mtime - w.mtime) > 1) need.push(rel);
  }
  for (const rel of mac.keys()) if (!windows.has(rel)) stale.push(rel);
  need.sort(); stale.sort();
  return { need, stale };
}

// ------------------------------------------------------------------ the frame reader

// Splits the session's stdin into requests. A W request carries `len` raw bytes after its header line.
export class FrameReader {
  constructor(onFrame) { this.onFrame = onFrame; this.buf = Buffer.alloc(0); this.pending = null; this.listing = null; }
  push(chunk) {
    this.buf = this.buf.length ? Buffer.concat([this.buf, chunk]) : chunk;
    for (;;) {
      if (this.pending) {
        if (this.buf.length < this.pending.len) return;
        const data = this.buf.subarray(0, this.pending.len);
        this.buf = this.buf.subarray(this.pending.len);
        const p = this.pending; this.pending = null;
        this.onFrame({ type: 'W', path: p.path, mtime: p.mtime, data: Buffer.from(data) });
        continue;
      }
      const nl = this.buf.indexOf(10);
      if (nl < 0) return;
      const line = this.buf.subarray(0, nl).toString('utf8').replace(/\r$/, '');
      this.buf = this.buf.subarray(nl + 1);
      if (this.listing) {
        const m = /^(\d+) (\d+) (.+)$/.exec(line);
        if (m) this.listing.entries.set(m[3], { size: Number(m[1]), mtime: Number(m[2]) });
        if (--this.listing.left === 0) { const l = this.listing; this.listing = null; this.onFrame({ type: 'L', entries: l.entries }); }
        continue;
      }
      this.line(line);
    }
  }
  line(line) {
    const sp = line.indexOf(' ');
    const op = sp < 0 ? line : line.slice(0, sp);
    const rest = sp < 0 ? '' : line.slice(sp + 1);
    if (op === 'W') {
      const m = /^(\d+) (\d+) (.+)$/.exec(rest);
      if (!m) { this.onFrame({ type: 'bad', line }); return; }
      this.pending = { len: Number(m[1]), mtime: Number(m[2]), path: m[3] };
    } else if (op === 'L') {
      const n = Number(rest);
      if (!Number.isInteger(n) || n < 0) { this.onFrame({ type: 'bad', line }); return; }
      if (n === 0) this.onFrame({ type: 'L', entries: new Map() });
      else this.listing = { left: n, entries: new Map() };
    } else if (op === 'D') this.onFrame({ type: 'D', path: rest });
    else if (op === 'S') this.onFrame({ type: 'S', seq: rest });
    else if (op === 'I') {
      const [kind, ...v] = rest.split(' ');
      this.onFrame({ type: 'I', kind, value: v.join(' ') });
    } else if (op === 'C') {
      const m = /^(\S+) (\S+) ?(.*)$/.exec(rest);
      if (!m) { this.onFrame({ type: 'bad', line }); return; }
      let args = {};
      try { args = m[3] ? JSON.parse(m[3]) : {}; } catch { this.onFrame({ type: 'bad', line }); return; }
      this.onFrame({ type: 'C', id: m[1], verb: m[2], args });
    } else if (op !== '') this.onFrame({ type: 'bad', line });
  }
}

// Writes one file the way an editor's save should land: a temp file beside it, then a rename, so Metro never reads half a file.
export function writeFileAtomic(dir, rel, data, mtimeMs) {
  const abs = path.join(dir, rel);
  const parent = path.dirname(abs);
  fs.mkdirSync(parent, { recursive: true });
  let mode = /\.(sh|command)$/.test(rel) ? 0o755 : 0o644;
  try {
    const st = fs.lstatSync(abs);
    if (st.isDirectory()) fs.rmSync(abs, { recursive: true, force: true });   // a folder became a file on Windows
    else mode = st.mode & 0o777;
  } catch { /* new file */ }
  const tmp = path.join(parent, `.${path.basename(abs)}.wsmdev-${process.pid}.tmp`);
  fs.writeFileSync(tmp, data, { mode });
  fs.chmodSync(tmp, mode);
  if (mtimeMs > 0) { const t = mtimeMs / 1000; fs.utimesSync(tmp, t, t); }
  fs.renameSync(tmp, abs);
}

// ------------------------------------------------------------------ macbuild, eas.json and the fingerprint

// macbuild's checkout (the folder holding lib/fingerprint.mjs), from the `macbuild` on PATH.
export function macbuildRoot(env = process.env) {
  if (env.WSM_DEV_MACBUILD) return env.WSM_DEV_MACBUILD;
  const bin = which('macbuild', env);
  if (!bin) return '';
  let real = bin;
  try { real = fs.realpathSync(bin); } catch { /* keep */ }
  const root = path.resolve(path.dirname(real), '..');
  return isFile(path.join(root, 'lib', 'fingerprint.mjs')) ? root : '';
}

// macbuild's registered projects (name|path per line).
export function parseProjects(text) {
  const out = new Map();
  for (const line of (text || '').split('\n')) {
    const i = line.indexOf('|');
    if (i > 0) out.set(line.slice(0, i), line.slice(i + 1).trim());
  }
  return out;
}
export function projectsFile(env = process.env) { return env.MACBUILD_PROJECTS || path.join(home(env), '.config', 'macbuild', 'projects.conf'); }

// The Mac copy: --dir, else where macbuild has the project, else ~/build/<name>.
export function resolveDir(name, dir, env = process.env) {
  if (dir) return path.resolve(expandHome(dir, env));
  const reg = parseProjects(readText(projectsFile(env))).get(name);
  if (reg) return path.resolve(expandHome(reg, env));
  return path.join(home(env), 'build', name);
}

// eas.json build profiles with `extends` followed, as macbuild's lib/profile.mjs reads them.
export function readProfiles(eas) {
  const build = (eas && typeof eas.build === 'object' && eas.build) || {};
  const value = (name, keys, seen = new Set()) => {
    if (!build[name] || seen.has(name)) return undefined;
    seen.add(name);
    const own = keys.reduce((node, k) => node?.[k], build[name]);
    return own !== undefined ? own : build[name].extends ? value(build[name].extends, keys, seen) : undefined;
  };
  return Object.keys(build).map((name) => ({
    name, developmentClient: Boolean(value(name, ['developmentClient'])), simulator: Boolean(value(name, ['ios', 'simulator'])),
  }));
}
export function envOf(eas, name, seen = new Set()) {
  const build = (eas && eas.build) || {};
  if (!build[name] || seen.has(name)) return {};
  seen.add(name);
  const parent = build[name].extends ? envOf(eas, build[name].extends, seen) : {};
  const own = build[name].env && typeof build[name].env === 'object' && !Array.isArray(build[name].env) ? build[name].env : {};
  return { ...parent, ...own };
}
// The profile `wsm dev` builds: the one asked for, else a development-client simulator profile (named "simulator" first).
export function pickProfile(profiles, wanted) {
  if (wanted) {
    const p = profiles.find((x) => x.name === wanted);
    if (!p) return { error: `eas.json has no build profile "${wanted}"` };
    if (!p.simulator) return { error: `profile "${wanted}" is not a simulator build (set "ios": {"simulator": true})` };
    return { name: p.name, devClient: p.developmentClient };
  }
  const ok = profiles.filter((p) => p.simulator && p.developmentClient);
  const p = ok.find((x) => x.name === 'simulator') || ok.find((x) => /sim/i.test(x.name)) || ok[0];
  if (!p) return { error: 'eas.json has no build profile with "developmentClient": true and "ios": {"simulator": true}' };
  return { name: p.name, devClient: true };
}

// macbuild's fingerprints file: name|profile|platform|fingerprint|artifact|time. The newest build of this fingerprint whose
// file still exists and still holds that build (a later build can overwrite the same path): what `--skip-unchanged` reuses.
export function reusableArtifact(text, name, profile, fp, exists = isFile) {
  if (!fp) return '';
  const last = new Map();
  const hits = [];
  for (const line of (text || '').split('\n')) {
    const f = line.split('|');
    if (f.length < 6) continue;
    last.set(f[4], f[3]);
    if (f[0] === name && f[1] === profile && f[2] === 'ios' && f[3] === fp) hits.push(f[4]);
  }
  for (let i = hits.length - 1; i >= 0; i--) if (last.get(hits[i]) === fp && exists(hits[i])) return hits[i];
  return '';
}
export function fingerprintsFile(env = process.env) { return path.join(home(env), '.local', 'share', 'macbuild', 'fingerprints'); }

// The native fingerprint of the Mac copy, computed exactly as macbuild does (its lib/fingerprint.mjs, under the profile's env,
// since app.config.js may read APP_VARIANT). Without macbuild, the project's own @expo/fingerprint. "" when neither works.
export async function fingerprint(dir, profile, env = process.env) {
  const eas = readJSON(path.join(dir, 'eas.json'));
  const penv = { ...env, ...Object.fromEntries(Object.entries(envOf(eas, profile)).map(([k, v]) => [k, String(v)])) };
  const root = macbuildRoot(env);
  if (root) {
    const r = await runAsync(process.execPath, [path.join(root, 'lib', 'fingerprint.mjs'), dir, 'ios'], { env: penv, timeout: 180000 });
    const hash = r.out.trim().split('\n').pop() || '';
    return { hash: /^[0-9a-f]{20,}$/i.test(hash) ? hash : '', source: 'macbuild' };
  }
  // The same code as macbuild's lib/fingerprint.mjs, in a child so the profile's env stays out of this process.
  const script = "import { createRequire } from 'node:module'; import { join } from 'node:path'; const dir = process.argv[1];" +
    "try { const { createFingerprintAsync } = createRequire(join(dir, 'package.json'))('@expo/fingerprint');" +
    "const f = await createFingerprintAsync(dir, { platforms: ['ios'] }); if (f?.hash) console.log(f.hash); } catch {}";
  const r = await runAsync(process.execPath, ['--input-type=module', '-e', script, dir], { env: penv, timeout: 180000 });
  const hash = r.out.trim().split('\n').pop() || '';
  return /^[0-9a-f]{20,}$/i.test(hash) ? { hash, source: 'expo' } : { hash: '', source: '' };
}

function runAsync(cmd, args, opts = {}) {
  return new Promise((resolve) => {
    const c = spawn(cmd, args, { env: opts.env ?? process.env, cwd: opts.cwd, stdio: ['ignore', 'pipe', 'pipe'] });
    let out = ''; let err = '';
    c.stdout.on('data', (d) => { out += d; });
    c.stderr.on('data', (d) => { err += d; });
    const t = opts.timeout ? setTimeout(() => c.kill('SIGKILL'), opts.timeout) : null;
    c.on('error', (e) => { if (t) clearTimeout(t); resolve({ code: 127, out, err: String(e.message) }); });
    c.on('close', (code) => { if (t) clearTimeout(t); resolve({ code: code ?? 1, out, err }); });
  });
}

// ------------------------------------------------------------------ JavaScript dependencies of the Mac copy

const LOCKFILES = ['bun.lock', 'bun.lockb', 'pnpm-lock.yaml', 'yarn.lock', 'package-lock.json'];
export function depsCommand(lockfiles) {
  const has = (f) => lockfiles.includes(f);
  if (has('bun.lock') || has('bun.lockb')) return ['bun', 'install', '--frozen-lockfile'];
  if (has('pnpm-lock.yaml')) return ['pnpm', 'install', '--frozen-lockfile'];
  if (has('yarn.lock')) return ['yarn', 'install', '--frozen-lockfile'];
  if (has('package-lock.json')) return ['npm', 'ci', '--no-audit', '--no-fund'];
  return ['npm', 'install', '--no-audit', '--no-fund'];
}
// node_modules is current when it exists and was installed from this package.json and lockfile (a marker wsm dev writes).
export function depsStamp(dir) {
  const h = createHash('sha256');
  for (const f of ['package.json', ...LOCKFILES]) { const t = readText(path.join(dir, f)); h.update(`${f}\0${t ?? ''}\0`); }
  return h.digest('hex');
}
export function depsState(dir) {
  const lockfiles = LOCKFILES.filter((f) => isFile(path.join(dir, f)));
  const stamp = depsStamp(dir);
  const marker = readText(path.join(dir, 'node_modules', '.wsm-dev-deps'));
  const present = isDir(path.join(dir, 'node_modules'));
  // node_modules that someone else installed (macbuild, the user) counts as current until package.json or a lockfile changes.
  return { present, current: present && (marker === null ? true : marker.trim() === stamp), stamp, command: depsCommand(lockfiles) };
}
function markDeps(dir) { try { fs.writeFileSync(path.join(dir, 'node_modules', '.wsm-dev-deps'), `${depsStamp(dir)}\n`); } catch { /* best effort */ } }

// ------------------------------------------------------------------ the simulator

// `xcrun simctl list devices available -j` -> the device wsm dev uses: the one asked for (name or UDID), else a booted
// iPhone, else any booted device, else an iPhone of the newest iOS runtime.
export function pickSimulator(list, wanted) {
  const devices = [];
  for (const [runtime, ds] of Object.entries(list?.devices || {})) {
    const m = /iOS[-.](\d+)[-.](\d+)/.exec(runtime);
    if (!m) continue;
    const ver = Number(m[1]) * 100 + Number(m[2]);
    for (const d of ds || []) if (d.isAvailable !== false) devices.push({ udid: d.udid, name: d.name, state: d.state, ver });
  }
  if (wanted) return devices.find((d) => d.udid === wanted) || devices.find((d) => d.name === wanted) || null;
  const iphone = (d) => /^iPhone/.test(d.name);
  return devices.find((d) => d.state === 'Booted' && iphone(d)) || devices.find((d) => d.state === 'Booted') ||
    [...devices].filter(iphone).sort((a, b) => b.ver - a.ver)[0] || null;
}
function simulators(env = process.env) {
  const r = run('xcrun', ['simctl', 'list', 'devices', 'available', '-j'], { timeout: 60000, env });
  if (r.code !== 0) return null;
  try { return JSON.parse(r.out); } catch { return null; }
}

// The dev client's deep link for a Metro URL. Expo's dev client registers exp+<slug>; any scheme of the app works too.
export function pickScheme(schemes, bundleId) {
  const s = (schemes || []).filter((x) => typeof x === 'string' && x && x !== bundleId);
  return s.find((x) => x.startsWith('exp+')) || s[0] || '';
}
export function devClientLink(scheme, metroUrl) {
  return `${scheme}://expo-development-client/?url=${encodeURIComponent(metroUrl)}`;
}

export function statePath(name, env = process.env) { return path.join(stateDir(env), `${name}.json`); }
export function readState(name, env = process.env) { return readJSON(statePath(name, env)) || {}; }
function writeState(name, st, env = process.env) {
  fs.mkdirSync(stateDir(env), { recursive: true });
  const file = statePath(name, env);
  fs.writeFileSync(`${file}.tmp`, `${JSON.stringify(st, null, 1)}\n`);
  fs.renameSync(`${file}.tmp`, file);
}

function appOnSimulator(udid, bundleId, env = process.env) {
  if (!udid || !bundleId) return false;
  return run('xcrun', ['simctl', 'get_app_container', udid, bundleId], { timeout: 30000, env }).code === 0;
}

// ------------------------------------------------------------------ verbs

export async function probe({ name, dir, profile, simulator }, env = process.env) {
  if (!validName(name)) return { ok: false, error: `bad project name: ${name}` };
  const d = resolveDir(name, dir, env);
  const out = { ok: true, version: VERSION, name, dir: d, exists: isDir(d), node: process.version };
  out.macbuild = macbuildRoot(env);
  out.registered = parseProjects(readText(projectsFile(env))).get(name) || '';
  if (!out.exists) return out;
  out.packageJson = isFile(path.join(d, 'package.json'));
  const eas = readJSON(path.join(d, 'eas.json'));
  out.easJson = Boolean(eas);
  const pick = pickProfile(readProfiles(eas), profile);
  out.profile = pick.name || '';
  out.profileError = pick.error || '';
  out.deps = depsState(d);
  out.expoCli = isFile(path.join(d, 'node_modules', 'expo', 'bin', 'cli'));
  const sims = simulators(env);
  const sim = sims ? pickSimulator(sims, simulator) : null;
  out.simulator = sim ? { udid: sim.udid, name: sim.name, state: sim.state } : null;
  if (!sims) out.simulatorError = 'xcrun simctl did not answer (is Xcode installed and set up?)';
  else if (!sim) out.simulatorError = simulator ? `no simulator named ${simulator}` : 'no iPhone simulator (add one in Xcode > Window > Devices and Simulators)';
  const st = readState(name, env);
  out.installed = { fingerprint: st.fingerprint || '', udid: st.udid || '', bundleId: st.bundleId || '', schemes: st.schemes || [], profile: st.profile || '' };
  out.installed.onSimulator = Boolean(sim && st.udid === sim.udid && appOnSimulator(sim.udid, st.bundleId, env));
  if (out.profile && out.packageJson) {
    const f = await fingerprint(d, out.profile, env);
    out.fingerprint = f.hash;
    out.fingerprintSource = f.source;
    out.artifact = reusableArtifact(readText(fingerprintsFile(env)), name, out.profile, f.hash);
  } else {
    out.fingerprint = ''; out.artifact = '';
  }
  return out;
}

export async function deps({ dir }, onLine) {
  const s = depsState(dir);
  if (s.current) return { ok: true, ran: false };
  const [cmd, ...args] = s.command;
  onLine?.(`installing JavaScript dependencies in the Mac copy: ${s.command.join(' ')}`);
  const r = await runAsync(cmd, args, { cwd: dir, timeout: 30 * 60000 });
  for (const l of `${r.out}${r.err}`.split('\n').slice(-12)) if (l.trim()) onLine?.(l);
  if (r.code !== 0) return { ok: false, error: `${s.command.join(' ')} failed (exit ${r.code})` };
  markDeps(dir);
  return { ok: true, ran: true };
}

// A build runs detached from this session, so a dropped ssh connection doesn't lose 24 minutes: its output goes to
// <state>/<name>-build.log and its exit code to <name>-build.rc. Asking again while it runs follows the same build.
export function buildPaths(name, env = process.env) {
  const base = path.join(stateDir(env), `${name}-build`);
  return { log: `${base}.log`, rc: `${base}.rc`, pid: `${base}.pid` };
}
function alive(pid) { if (!pid) return false; try { process.kill(pid, 0); return true; } catch (e) { return e.code === 'EPERM'; } }
export async function build({ name, dir, profile }, onLine, env = process.env) {
  if (!validName(name)) return { ok: false, error: 'bad name' };
  const p = buildPaths(name, env);
  fs.mkdirSync(stateDir(env), { recursive: true });
  const running = Number((readText(p.pid) || '').trim());
  let started = null;
  if (!alive(running)) {
    const mb = which('macbuild', env);
    if (!mb) return { ok: false, error: 'macbuild is not installed in the Mac (https://github.com/fav-devs/macbuild): it builds the dev client' };
    const reg = parseProjects(readText(projectsFile(env))).get(name);
    if (!reg) {
      const r = run(mb, ['add', name, dir], { timeout: 60000, env });
      if (r.code !== 0) return { ok: false, error: `macbuild add ${name} failed: ${(r.out + r.err).trim().split('\n').pop()}` };
    } else if (path.resolve(expandHome(reg, env)) !== path.resolve(dir)) {
      return { ok: false, error: `macbuild has "${name}" at ${reg}, not ${dir}: run wsm dev with --mac-dir ${reg}` };
    }
    for (const f of [p.log, p.rc]) fs.rmSync(f, { force: true });
    const q = (s) => `'${String(s).replace(/'/g, `'\\''`)}'`;
    const line = `${q(mb)} ${q(name)} --profile ${q(profile)} --skip-unchanged > ${q(p.log)} 2>&1; echo $? > ${q(p.rc)}`;
    started = spawn('/bin/sh', ['-c', line], { detached: true, stdio: 'ignore', env, cwd: dir });
    fs.writeFileSync(p.pid, `${started.pid}\n`);
    started.unref();
  } else {
    onLine?.('following the build that is already running');
  }
  return followBuild(p, started, onLine, env);
}

// Follows a build's log until it ends: `tail -F` pushes the lines as macbuild writes them, and the build's end is an
// event too (our child's exit, or `caffeinate -w` on the build an earlier session started). Then the rest of the log,
// and the exit code macbuild's shell wrote.
async function followBuild(p, started, onLine, env) {
  let pos = 0; let part = '';
  const dec = new StringDecoder('utf8');
  const emit = (text, flush) => {
    part += text;
    const lines = part.split('\n');
    part = flush ? '' : lines.pop();
    for (const l of lines) if (l.trim()) onLine?.(l);
  };
  const tail = watcherChild('tail', ['-n', '+1', '-F', p.log], { stdio: ['ignore', 'pipe', 'ignore'], env });
  tail.on('error', () => { /* no tail: the rest is read at the end */ });
  tail.stdout?.on('data', (b) => { pos += b.length; emit(dec.write(b), false); });
  if (started) await new Promise((r) => { if (started.exitCode !== null) r(); else started.on('exit', r); });
  else await waitPid(Number((readText(p.pid) || '').trim()), env).done;
  tail.kill();
  try {
    const fd = fs.openSync(p.log, 'r');
    const st = fs.fstatSync(fd);
    if (st.size > pos) { const b = Buffer.alloc(st.size - pos); fs.readSync(fd, b, 0, b.length, pos); emit(dec.write(b), false); }
    fs.closeSync(fd);
  } catch { /* no log */ }
  emit(dec.end(), true);
  fs.rmSync(p.pid, { force: true });
  const rc = (readText(p.rc) || '').trim();
  if (rc === '') return { ok: false, error: `the build stopped without an exit code; log in the Mac: ${p.log}` };
  const code = Number(rc);
  return code === 0 ? { ok: true } : { ok: false, error: `the build failed (exit ${code}); log in the Mac: ${p.log}` };
}

// Info.plist of an .app as JSON (plutil ships with macOS).
function plist(file, env = process.env) {
  const r = run('plutil', ['-convert', 'json', '-o', '-', file], { timeout: 20000, env });
  if (r.code !== 0) return null;
  try { return JSON.parse(r.out); } catch { return null; }
}
export function schemesOf(info) {
  const out = [];
  for (const t of info?.CFBundleURLTypes || []) for (const s of t?.CFBundleURLSchemes || []) if (typeof s === 'string') out.push(s);
  return out;
}

function bootSimulator(udid, env = process.env) {
  const r = run('xcrun', ['simctl', 'boot', udid], { timeout: 180000, env });
  if (r.code !== 0 && !/current state: Booted/i.test(r.err)) return `could not boot the simulator: ${r.err.trim()}`;
  run('xcrun', ['simctl', 'bootstatus', udid], { timeout: 300000, env });
  run('open', ['-a', 'Simulator'], { timeout: 20000, env });
  return '';
}

export async function install({ name, artifact, udid, fingerprint: fp, profile }, env = process.env) {
  if (!validName(name) || !isFile(artifact) || !udid) return { ok: false, error: 'install needs a name, a build and a simulator' };
  const err = bootSimulator(udid, env);
  if (err) return { ok: false, error: err };
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'wsm-dev-app.'));
  try {
    let app = '';
    if (artifact.endsWith('.app') && isDir(artifact)) app = artifact;
    else {
      const t = run('tar', ['-xzf', artifact, '-C', tmp], { timeout: 300000, env });
      if (t.code !== 0) return { ok: false, error: `could not unpack ${artifact}: ${t.err.trim()}` };
      const find = (d, depth) => {
        for (const e of fs.readdirSync(d, { withFileTypes: true })) {
          const a = path.join(d, e.name);
          if (e.isDirectory() && e.name.endsWith('.app')) return a;
          if (e.isDirectory() && depth > 0) { const f = find(a, depth - 1); if (f) return f; }
        }
        return '';
      };
      app = find(tmp, 3);
    }
    if (!app) return { ok: false, error: 'no .app in the simulator build' };
    const info = plist(path.join(app, 'Info.plist'), env);
    const bundleId = info?.CFBundleIdentifier;
    if (!bundleId) return { ok: false, error: 'the .app has no bundle identifier' };
    const r = run('xcrun', ['simctl', 'install', udid, app], { timeout: 300000, env });
    if (r.code !== 0) return { ok: false, error: `simctl install failed: ${r.err.trim()}` };
    const schemes = schemesOf(info);
    writeState(name, { fingerprint: fp || '', udid, bundleId, schemes, profile: profile || '', artifact, installedAt: Date.now() }, env);
    return { ok: true, bundleId, schemes };
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
}

// Opens (or reloads) the app against a Metro URL. Without a URL scheme the app is just launched.
export function open({ name, udid, url }, env = process.env) {
  const st = readState(name, env);
  if (!st.bundleId || !udid) return { ok: false, error: 'the dev client is not installed' };
  const b = bootSimulator(udid, env);
  if (b) return { ok: false, error: b };
  const scheme = pickScheme(st.schemes, st.bundleId);
  if (scheme && url) {
    const r = run('xcrun', ['simctl', 'openurl', udid, devClientLink(scheme, url)], { timeout: 60000, env });
    if (r.code === 0) return { ok: true, how: 'link' };
  }
  const r = run('xcrun', ['simctl', 'launch', udid, st.bundleId], { timeout: 60000, env });
  return r.code === 0 ? { ok: true, how: 'launch' } : { ok: false, error: `simctl launch failed: ${r.err.trim()}` };
}

// launchctl in the simulator lists running apps as UIKitApplication:<bundle id>[...].
export function appRunning(launchctlList, bundleId) {
  return (launchctlList || '').split('\n').some((l) => l.includes(`UIKitApplication:${bundleId}[`));
}
// The app's process id from the simulator's `launchctl list` ("PID<tab>Status<tab>Label"; "-" when not running), or 0.
// A simulator app is an ordinary process of this Mac, so the id is one this Mac's tools can wait on.
export function appPid(launchctlList, bundleId) {
  for (const l of (launchctlList || '').split('\n')) {
    if (!l.includes(`UIKitApplication:${bundleId}[`)) continue;
    const pid = Number(l.trim().split(/\s+/)[0]);
    if (Number.isInteger(pid) && pid > 0) return pid;
  }
  return 0;
}
// Children that only watch (tail -F, caffeinate -w) end with this process: an ssh connection that drops must not leave
// them behind. (A build is the exception: it runs detached on purpose.)
const watchers = new Set();
function watcherChild(cmd, args, opts) {
  const c = spawn(cmd, args, opts);
  watchers.add(c);
  c.on('exit', () => watchers.delete(c));
  c.on('error', () => watchers.delete(c));
  return c;
}
process.on('exit', () => { for (const c of watchers) { try { c.kill(); } catch { /* gone */ } } });

// Waits for a process of this Mac to end, without polling: `caffeinate -w` wakes on the kernel's exit notification (and
// keeps the Mac from idle-sleeping meanwhile, which a running dev loop wants anyway). { done: Promise<void>, stop() }.
export function waitPid(pid, env = process.env) {
  let c = null;
  const done = new Promise((resolve) => {
    try {
      c = watcherChild('caffeinate', ['-i', '-w', String(pid)], { stdio: 'ignore', env });
      c.on('exit', () => resolve());
      c.on('error', () => resolve());
    } catch { resolve(); }
  });
  return { done, stop: () => { try { c?.kill(); } catch { /* gone */ } } };
}
export function aliveCheck({ name, udid }, env = process.env) {
  const st = readState(name, env);
  if (!st.bundleId || !udid) return { ok: true, running: false, booted: false };
  const r = run('xcrun', ['simctl', 'spawn', udid, 'launchctl', 'list'], { timeout: 20000, env });
  if (r.code !== 0) return { ok: true, running: false, booted: false };
  return { ok: true, running: appRunning(r.out, st.bundleId), booted: true };
}

// ------------------------------------------------------------------ the session

export function session({ name, dir }, io = { input: process.stdin, write: (s) => process.stdout.write(s), env: process.env }) {
  const env = io.env || process.env;
  const d = resolveDir(name, dir, env);
  const rules = new Rules();
  const send = (line) => io.write(`${line}\n`);
  let files = 0; let bytes = 0; let first = 0;
  // The app, after each open: found once in the simulator's launchctl list (it may take a few seconds to start), then
  // waited on; "A stopped" is pushed when it ends (a crash, or the person closed it). A newer open replaces the watch.
  let watch = null; let gen = 0;
  const unwatch = () => { gen++; watch?.stop(); watch = null; };
  const watchApp = async (udid) => {
    unwatch();
    const mine = gen;
    const bid = readState(name, env).bundleId;
    let pid = 0;
    const tries = Math.max(1, Math.round((Number(env.WSM_DEV_APP_START_MS) || 10000) / 500));
    for (let i = 0; i < tries && !pid && mine === gen; i++) {
      const r = await runAsync('xcrun', ['simctl', 'spawn', udid, 'launchctl', 'list'], { env, timeout: 20000 });
      pid = r.code === 0 ? appPid(r.out, bid) : 0;
      if (!pid) await new Promise((res) => setTimeout(res, 500));
    }
    if (mine !== gen) return;
    if (!pid) { send('A stopped'); return; }
    send(`A running ${pid}`);
    watch = waitPid(pid, env);
    await watch.done;
    if (mine === gen) { watch = null; send('A stopped'); }
  };
  const control = async (f) => {
    const reply = (obj) => send(`R ${f.id} ${JSON.stringify(obj)}`);
    const line = (text) => send(`O ${f.id} ${String(text).replace(/[\r\n]+/g, ' ')}`);
    try {
      const a = { name, dir: d, ...f.args };
      if (f.verb === 'probe') reply(await probe({ name, dir: d, profile: a.profile, simulator: a.simulator }, env));
      else if (f.verb === 'fingerprint') reply({ ok: true, ...(await fingerprint(d, a.profile, env)) });
      else if (f.verb === 'deps') reply(await deps({ dir: d }, line));
      else if (f.verb === 'build') reply(await build({ name, dir: d, profile: a.profile }, line, env));
      else if (f.verb === 'install') reply(await install({ name, ...a }, env));
      else if (f.verb === 'open') {
        const r = open({ name, udid: a.udid, url: a.url }, env);
        reply(r);
        if (r.ok && a.watch !== false) watchApp(a.udid);
      }
      else if (f.verb === 'alive') reply(aliveCheck({ name, udid: a.udid }, env));
      else if (f.verb === 'prune') {
        let n = 0;
        for (const rel of a.paths || []) if (safeRel(rel) && !rules.ignored(rel)) { fs.rmSync(path.join(d, rel), { force: true }); n++; }
        reply({ ok: true, removed: n });
      } else if (f.verb === 'ping') reply({ ok: true, version: VERSION, dir: d });
      else reply({ ok: false, error: `unknown verb ${f.verb}` });
    } catch (e) {
      reply({ ok: false, error: String(e?.message || e) });
    }
  };
  const reader = new FrameReader((f) => {
    try {
      if (f.type === 'I') { if (f.kind === 'clear') { rules.seg.clear(); rules.path = []; rules.suffix = []; rules.prefix = []; } else rules.add(f.kind, f.value); }
      else if (f.type === 'L') {
        fs.mkdirSync(d, { recursive: true });
        const { need, stale } = diffTree(f.entries, walk(d, rules));
        send(`N ${need.length}`); for (const r of need) send(r);
        send(`X ${stale.length}`); for (const r of stale) send(r);
      } else if (f.type === 'W') {
        if (!first) first = Date.now();
        if (!safeRel(f.path) || rules.ignored(f.path)) { send(`E refused ${f.path}`); return; }
        writeFileAtomic(d, f.path, f.data, f.mtime);
        files++; bytes += f.data.length;
      } else if (f.type === 'D') {
        if (!first) first = Date.now();
        if (!safeRel(f.path) || rules.ignored(f.path)) { send(`E refused ${f.path}`); return; }
        fs.rmSync(path.join(d, f.path), { recursive: true, force: true });
        files++;
      } else if (f.type === 'S') {
        send(`S ${f.seq} ${files} ${bytes} ${first ? Date.now() - first : 0}`);
        files = 0; bytes = 0; first = 0;
      } else if (f.type === 'C') control(f);
      else send(`E bad request: ${String(f.line).slice(0, 200)}`);
    } catch (e) {
      send(`E ${f.path || f.type}: ${String(e?.message || e)}`);
    }
  });
  io.input.on('data', (c) => reader.push(c));
  return new Promise((resolve) => io.input.on('end', () => { unwatch(); resolve(); }));
}

// ------------------------------------------------------------------ Metro in the Mac

// The first port from `from` that nothing on this Mac listens on (127.0.0.1; Metro binds there with --localhost).
export function freePort(from, tries = 20) {
  return new Promise((resolve) => {
    const attempt = (p, left) => {
      if (left === 0) { resolve(0); return; }
      const s = net.createServer();
      s.once('error', () => attempt(p + 1, left - 1));
      s.listen(p, '127.0.0.1', () => s.close(() => resolve(p)));
    };
    attempt(from, tries);
  });
}

export function metroArgs(dir, port) {
  if (isFile(path.join(dir, 'node_modules', 'expo', 'bin', 'cli'))) {
    return [path.join(dir, 'node_modules', 'expo', 'bin', 'cli'), 'start', '--dev-client', '--localhost', '--port', String(port)];
  }
  if (isFile(path.join(dir, 'node_modules', 'react-native', 'cli.js'))) {
    return [path.join(dir, 'node_modules', 'react-native', 'cli.js'), 'start', '--host', '127.0.0.1', '--port', String(port)];
  }
  return null;
}

async function metro({ dir, port }) {
  const p = await freePort(Number(port) || 8081);
  if (!p) { console.log('EXIT no free port'); process.exit(1); }
  const args = metroArgs(dir, p);
  if (!args) { console.log('EXIT no Expo or React Native CLI in node_modules (install the dependencies first)'); process.exit(1); }
  console.log(`PORT ${p}`);
  const env = { ...process.env, REACT_NATIVE_PACKAGER_HOSTNAME: 'localhost', FORCE_COLOR: '0' };
  delete env.CI;   // CI=1 turns Metro's file watching off
  const c = spawn(process.execPath, args, { cwd: dir, env, detached: true, stdio: ['pipe', 'pipe', 'pipe'] });
  const fwd = (s) => s.on('data', (b) => { for (const l of b.toString('utf8').split('\n')) if (l.trim()) console.log(`M ${l}`); });
  fwd(c.stdout); fwd(c.stderr);
  const stop = () => { try { process.kill(-c.pid, 'SIGINT'); } catch { /* gone */ } setTimeout(() => { try { process.kill(-c.pid, 'SIGKILL'); } catch { /* gone */ } process.exit(0); }, 3000).unref(); };
  process.stdin.on('end', stop);
  process.stdin.resume();
  process.on('SIGTERM', stop);
  process.on('SIGHUP', stop);
  c.on('exit', (code) => { console.log(`EXIT ${code}`); process.exit(code ?? 1); });
  // Ready: Metro answers /status. Asked when Metro prints something (Expo prints "Waiting on http://..." once it
  // listens), not on a timer.
  const ready = readyCheck(async () => {
    const r = await fetch(`http://127.0.0.1:${p}/status`, { signal: AbortSignal.timeout(2000) });
    return (await r.text()).includes('packager-status:running');
  }, () => console.log('READY'));
  c.stdout.on('data', ready); c.stderr.on('data', ready);
}

// Calls check() on each trigger until it says yes once, then done(). One check at a time: a trigger during a check
// makes one more check after it.
export function readyCheck(check, done) {
  let state = 'waiting'; let again = false;
  const go = async () => {
    if (state === 'ready') return;
    if (state === 'checking') { again = true; return; }
    state = 'checking';
    let ok = false;
    try { ok = await check(); } catch { ok = false; }
    if (ok) { state = 'ready'; done(); return; }
    state = 'waiting';
    if (again) { again = false; go(); }
  };
  return () => { go(); };
}

// ------------------------------------------------------------------ the bench's hot-update probe

// Connects to Metro like the app does (manifest -> bundle -> /hot, register-entrypoints) and prints
// "U <epoch ms> <modules>" for every update Metro pushes. Used by `wsm dev bench`, from where the simulator would be.
export function bundleUrlFrom(manifest, base) {
  const u = manifest?.launchAsset?.url;
  if (typeof u !== 'string') return '';
  return u.replace(/^https?:\/\/[^/]+/, base.replace(/\/+$/, ''));
}
async function hmrProbe({ url }) {
  const base = url.replace(/\/+$/, '');
  let bundle = '';
  try {
    const r = await fetch(`${base}/`, { headers: { 'expo-platform': 'ios', accept: 'application/expo+json,application/json' } });
    bundle = bundleUrlFrom(await r.json(), base);
  } catch { /* not Expo */ }
  if (!bundle) bundle = `${base}/index.bundle?platform=ios&dev=true&minify=false`;
  const t0 = Date.now();
  const b = await fetch(bundle);
  const body = await b.text();
  console.log(`B ${b.status} ${body.length} ${Date.now() - t0}`);
  const ws = new WebSocket(`${base.replace(/^http/, 'ws')}/hot`);
  ws.onopen = () => ws.send(JSON.stringify({ type: 'register-entrypoints', entryPoints: [bundle] }));
  ws.onmessage = (e) => {
    let m; try { m = JSON.parse(e.data); } catch { return; }
    if (m.type === 'bundle-registered') console.log('READY');
    else if (m.type === 'update' && !m.body?.isInitialUpdate) console.log(`U ${Date.now()} ${(m.body?.modified?.length || 0) + (m.body?.added?.length || 0)}`);
    else if (m.type === 'error') console.log(`E ${JSON.stringify(m.body).slice(0, 300)}`);
  };
  ws.onclose = () => { console.log('EXIT closed'); process.exit(1); };
  process.stdin.on('end', () => process.exit(0));
  process.stdin.resume();
}

// ------------------------------------------------------------------ main

export function parseArgs(argv) {
  const out = { _: [] };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a.startsWith('--')) { const k = a.slice(2); out[k] = i + 1 < argv.length && !argv[i + 1].startsWith('--') ? argv[++i] : true; }
    else out._.push(a);
  }
  return out;
}

async function main() {
  const a = parseArgs(process.argv.slice(2));
  const verb = a._[0];
  if (verb === 'session') {
    if (!validName(a.name)) { console.log(`E bad project name: ${a.name}`); process.exit(2); }
    for (const sig of ['SIGHUP', 'SIGTERM', 'SIGINT']) process.on(sig, () => process.exit(0));   // runs the 'exit' cleanup
    await session({ name: a.name, dir: a.dir });
    process.exit(0);
  } else if (verb === 'metro') await metro({ dir: resolveDir(a.name || 'x', a.dir), port: a.port });
  else if (verb === 'hmr-probe') await hmrProbe({ url: a.url });
  else if (verb === 'probe') console.log(JSON.stringify(await probe({ name: a.name, dir: a.dir, profile: a.profile, simulator: a.simulator })));
  else if (verb === 'version') console.log(VERSION);
  else { console.error('usage: wsmg dev session|metro|hmr-probe|probe|version (src/wsm-guest/dev/wsm-dev.mjs; docs/wsm-dev.md)'); process.exit(2); }
}

if (process.argv[1] && pathToFileURL(fs.realpathSync(process.argv[1])).href === pathToFileURL(fs.realpathSync(fileURLToPath(import.meta.url))).href) {
  main().catch((e) => { console.log(`E ${e?.stack || e}`); process.exit(1); });
}
