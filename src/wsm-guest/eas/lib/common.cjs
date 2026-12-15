'use strict';
// Shared by the EAS pre-stage tools (docs/eas-prestage.md). Node 18+, no dependencies.

const crypto = require('crypto');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { spawn } = require('child_process');

const PREFIX = '[wsm-eas]';

function sha256(...parts) {
  const h = crypto.createHash('sha256');
  for (const p of parts) h.update(typeof p === 'string' ? p : Buffer.isBuffer(p) ? p : JSON.stringify(p)).update('\0');
  return h.digest('hex');
}

async function sha256File(file) {
  return new Promise((resolve, reject) => {
    const h = crypto.createHash('sha256');
    fs.createReadStream(file).on('error', reject).on('data', d => h.update(d)).on('end', () => resolve(h.digest('hex')));
  });
}

// Cache root: WSM_EAS_CACHE_DIR, else ~/Library/Caches/WSM/eas-prestage (macOS) or $XDG_CACHE_HOME/wsm/eas-prestage.
function cacheRoot() {
  if (process.env.WSM_EAS_CACHE_DIR) return path.resolve(process.env.WSM_EAS_CACHE_DIR);
  if (process.platform === 'darwin') return path.join(os.homedir(), 'Library', 'Caches', 'WSM', 'eas-prestage');
  return path.join(process.env.XDG_CACHE_HOME || path.join(os.homedir(), '.cache'), 'wsm', 'eas-prestage');
}

// One cache directory per project root, so two checkouts never share chunks by accident.
function projectCacheDir(root) {
  return path.join(cacheRoot(), 'p-' + sha256(path.resolve(root)).slice(0, 16));
}

function envFlag(name, dflt = false) {
  const v = process.env[name];
  if (v === undefined || v === '') return dflt;
  return !/^(0|false|no|off)$/i.test(v);
}

function log(msg) {
  if (envFlag('WSM_EAS_QUIET')) return;
  process.stderr.write(`${PREFIX} ${msg}\n`);
}

// Appends one JSON line to <cache>/timings.jsonl (read by `wsm-eas timings`). Never throws.
function recordTiming(entry) {
  try {
    const dir = cacheRoot();
    fs.mkdirSync(dir, { recursive: true });
    fs.appendFileSync(path.join(dir, 'timings.jsonl'), JSON.stringify({ t: new Date().toISOString(), ...entry }) + '\n');
  } catch { /* timing is best effort */ }
}

function run(cmd, args, opts = {}) {
  return new Promise((resolve, reject) => {
    const p = spawn(cmd, args, { cwd: opts.cwd, env: opts.env || process.env, stdio: ['ignore', 'pipe', 'pipe'] });
    const out = []; const err = [];
    p.stdout.on('data', d => out.push(d));
    p.stderr.on('data', d => err.push(d));
    p.on('error', reject);
    p.on('close', code => {
      const stdout = Buffer.concat(out).toString(opts.encoding || 'utf8');
      const stderr = Buffer.concat(err).toString();
      if (code !== 0 && !opts.allowFail) {
        const e = new Error(`${cmd} ${args.join(' ')} exited ${code}: ${stderr.trim()}`);
        e.code = code; e.stdout = stdout; e.stderr = stderr;
        reject(e);
      } else resolve({ code, stdout, stderr });
    });
  });
}

async function git(cwd, args, opts = {}) {
  return (await run('git', args, { cwd, ...opts })).stdout;
}

// Runs fn over items with at most `limit` in flight; keeps order of results.
async function pool(items, limit, fn) {
  const results = new Array(items.length);
  let next = 0;
  async function worker() {
    while (next < items.length) {
      const i = next++;
      results[i] = await fn(items[i], i);
    }
  }
  await Promise.all(Array.from({ length: Math.min(limit, items.length) }, worker));
  return results;
}

function writeFileAtomic(file, data) {
  const tmp = `${file}.${process.pid}.${crypto.randomBytes(4).toString('hex')}.tmp`;
  fs.writeFileSync(tmp, data);
  fs.renameSync(tmp, file);
}

function readJson(file, dflt = null) {
  try { return JSON.parse(fs.readFileSync(file, 'utf8')); } catch { return dflt; }
}

// Finds an installed eas-cli package root: explicit dir, EAS_CLI_DIR, or `eas` on PATH.
function findEasCli(explicit) {
  const tryDir = d => {
    if (!d) return null;
    try {
      const pj = JSON.parse(fs.readFileSync(path.join(d, 'package.json'), 'utf8'));
      if (pj.name === 'eas-cli') return path.resolve(d);
    } catch { /* not it */ }
    const nm = path.join(d, 'node_modules', 'eas-cli');
    if (d !== nm && fs.existsSync(nm)) return tryDir(nm);
    return null;
  };
  for (const d of [explicit, process.env.EAS_CLI_DIR]) {
    const r = tryDir(d);
    if (r) return r;
  }
  for (const dir of (process.env.PATH || '').split(path.delimiter)) {
    const bin = path.join(dir, 'eas');
    try {
      let real = fs.realpathSync(bin);
      for (let i = 0; i < 4; i++) {
        real = path.dirname(real);
        const r = tryDir(real);
        if (r) return r;
      }
    } catch { /* next */ }
  }
  return null;
}

function fmtMs(ms) { return ms >= 10000 ? `${(ms / 1000).toFixed(1)}s` : `${Math.round(ms)}ms`; }
function fmtBytes(n) {
  if (n >= 1 << 30) return `${(n / (1 << 30)).toFixed(2)} GB`;
  if (n >= 1 << 20) return `${(n / (1 << 20)).toFixed(1)} MB`;
  if (n >= 1 << 10) return `${(n / (1 << 10)).toFixed(1)} KB`;
  return `${n} B`;
}

module.exports = {
  PREFIX, sha256, sha256File, cacheRoot, projectCacheDir, envFlag, log, recordTiming, run, git, pool,
  writeFileAtomic, readJson, findEasCli, fmtMs, fmtBytes,
};
