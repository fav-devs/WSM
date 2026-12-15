'use strict';
// Cache for `expo-updates runtimeversion:resolve` as eas-cli runs it (docs/eas-prestage.md).
//
// The command evaluates the app config (app.json / app.config.*, .env files, the environment) and,
// with runtimeVersion { policy: "fingerprint" }, hashes the fingerprint sources (config, autolinked
// native modules, native directories, patches, ...). The cache key holds everything the command reads
// that this module can name:
//   - the command (args, cwd, project dir) and the expo-updates / expo / @expo/fingerprint versions;
//   - the environment, minus variables that change on every run (list below, WSM_EAS_RV_ENV_IGNORE adds);
//   - app.json, app.config.*, the local files app.config.* imports, package.json, .env*,
//     .fingerprintignore, fingerprint.config.js;
//   - the workspace root's package.json, lockfiles and workspace file;
//   - the install state (node_modules markers the package managers rewrite on each install).
// A cached fingerprint result is used only if every file and directory the fingerprint listed as a
// source still has the same size, mtime, ctime and inode. WSM_EAS_RV_CACHE=verify runs the command
// every time and logs whether the cached answer would have matched (for gaining confidence first).
// Not covered, so not safe: an app config that reads other files, the clock, the network, or an
// environment variable on the ignore list.

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const { sha256, writeFileAtomic, readJson, cacheRoot } = require('./common.cjs');

const FORMAT = 'wsm-eas-rv-v1';
const VOLATILE_ENV = [
  'PWD', 'OLDPWD', 'SHLVL', '_', 'COLUMNS', 'LINES', 'TERM_SESSION_ID', 'TERM_PROGRAM_VERSION', 'SECURITYSESSIONID',
  'SSH_AUTH_SOCK', 'SSH_AGENT_PID', 'SSH_CLIENT', 'SSH_CONNECTION', 'SSH_TTY', 'XPC_SERVICE_NAME', 'XPC_FLAGS',
  '__CF_USER_TEXT_ENCODING', 'Apple_PubSub_Socket_Render', 'LaunchInstanceID', 'WINDOWID', 'ITERM_SESSION_ID',
  'KITTY_WINDOW_ID', 'VSCODE_*', 'GIT_ASKPASS', 'WSM_EAS_*', 'NODE_OPTIONS', 'EAS_LOCAL_BUILD_PLUGIN_INPUT',
  'npm_lifecycle_*', 'npm_config_cache', 'INIT_CWD', 'CLAUDE*', 'OTEL_*',
];
const APP_FILES = ['app.json', 'app.config.js', 'app.config.ts', 'app.config.mjs', 'app.config.cjs', 'package.json',
  '.fingerprintignore', 'fingerprint.config.js', 'fingerprint.config.cjs', 'fingerprint.config.mjs'];
const ROOT_FILES = ['package.json', 'pnpm-workspace.yaml', 'pnpm-lock.yaml', 'yarn.lock', 'package-lock.json',
  'npm-shrinkwrap.json', 'bun.lock', 'bun.lockb', '.npmrc', '.yarnrc.yml', '.pnpmfile.cjs'];
const INSTALL_MARKERS = ['node_modules/.modules.yaml', 'node_modules/.package-lock.json', 'node_modules/.yarn-state.yml',
  'node_modules/.yarn-integrity', 'node_modules/.pnpm/lock.yaml', 'node_modules'];
const MAX_ENTRIES = 20;

function envIgnoreList() {
  const extra = (process.env.WSM_EAS_RV_ENV_IGNORE || '').split(',').map(s => s.trim()).filter(Boolean);
  return [...VOLATILE_ENV, ...extra];
}

function envMatches(name, pats) {
  return pats.some(p => (p.endsWith('*') ? name.startsWith(p.slice(0, -1)) : name === p));
}

// Values are keyed with a random per-machine salt, so the cache holds no secret and no plain hash of one.
function salt() {
  const f = path.join(cacheRoot(), '.salt');
  try { return fs.readFileSync(f, 'utf8'); } catch { /* first use */ }
  fs.mkdirSync(path.dirname(f), { recursive: true });
  const s = crypto.randomBytes(32).toString('hex');
  try { fs.writeFileSync(f, s, { flag: 'wx', mode: 0o600 }); } catch { /* another process won */ }
  return fs.readFileSync(f, 'utf8');
}

function keyedEnv(env) {
  const pats = envIgnoreList();
  const s = salt();
  const out = {};
  for (const k of Object.keys(env).sort()) {
    if (env[k] === undefined || envMatches(k, pats)) continue;
    out[k] = crypto.createHmac('sha256', s).update(String(env[k])).digest('hex').slice(0, 24);
  }
  return out;
}

function fileSig(p) {
  try {
    const st = fs.lstatSync(p, { bigint: true });
    if (st.isDirectory()) return `d:${st.mtimeNs}`;
    return `f:${crypto.createHash('sha256').update(fs.readFileSync(p)).digest('hex')}`;
  } catch { return 'missing'; }
}

function statSig(st) { return `${st.size}:${st.mtimeNs}:${st.ctimeNs}:${st.ino}:${st.mode}`; }

// Signature of a fingerprint source path: lstat data of the file, or of every path under the directory.
// `newest` (optional object) receives the latest mtime/ctime seen, in ns.
// A source that is a symbolic link (pnpm's node_modules/<pkg>) is followed: the fingerprint hashes
// what it points to, so the target's tree is what has to stay unchanged.
function sourceSig(abs, newest = {}) {
  let st;
  let prefix = '';
  try {
    const real = fs.realpathSync(abs);
    if (real !== abs) { prefix = `->${real}:`; abs = real; }
    st = fs.lstatSync(abs, { bigint: true });
  } catch { return 'missing'; }
  const see = s => { for (const t of [s.mtimeNs, s.ctimeNs]) if (!(newest.ns >= t)) newest.ns = t; };
  see(st);
  if (!st.isDirectory()) return prefix + statSig(st);
  const h = crypto.createHash('sha256');
  const stack = [''];
  while (stack.length) {
    const rel = stack.pop();
    let names;
    try { names = fs.readdirSync(path.join(abs, rel)).sort(); } catch { h.update(`unreadable:${rel}`); continue; }
    for (const n of names) {
      const r = rel ? `${rel}/${n}` : n;
      const s = fs.lstatSync(path.join(abs, r), { bigint: true });
      h.update(`${r}\0${s.isDirectory() ? 'd' : statSig(s)}\n`);
      see(s);
      if (s.isDirectory()) stack.push(r);
    }
  }
  return `${prefix}dir:${h.digest('hex')}`;
}

// Local modules app.config.* pulls in (require/import of ./ and ../ paths), followed recursively.
function configImports(projectDir) {
  const seen = new Set();
  const exts = ['', '.js', '.ts', '.cjs', '.mjs', '.json', '/index.js', '/index.ts'];
  const visit = file => {
    if (seen.has(file)) return;
    seen.add(file);
    let src;
    try { src = fs.readFileSync(file, 'utf8'); } catch { return; }
    const re = /(?:require\s*\(\s*|import\s*\(\s*|from\s+|import\s+)['"](\.{1,2}\/[^'"]+)['"]/g;
    let m;
    while ((m = re.exec(src))) {
      for (const e of exts) {
        const cand = path.resolve(path.dirname(file), m[1] + e);
        try { if (fs.statSync(cand).isFile()) { visit(cand); break; } } catch { /* next */ }
      }
    }
  };
  for (const f of ['app.config.js', 'app.config.ts', 'app.config.mjs', 'app.config.cjs']) {
    const p = path.join(projectDir, f);
    if (fs.existsSync(p)) visit(p);
  }
  return [...seen].sort();
}

function workspaceRoot(projectDir) {
  let d = path.resolve(projectDir);
  let found = d;
  for (;;) {
    if (ROOT_FILES.slice(1).some(f => fs.existsSync(path.join(d, f)))) found = d;
    if (fs.existsSync(path.join(d, '.git'))) return found;
    const up = path.dirname(d);
    if (up === d) return found;
    d = up;
  }
}

function pkgVersion(fromDir, name) {
  try {
    const p = require.resolve(`${name}/package.json`, { paths: [fromDir] });
    return JSON.parse(fs.readFileSync(p, 'utf8')).version;
  } catch { return null; }
}

// Everything the key is made of, by name, so a miss can say what changed.
function keyInputs({ projectDir, args, env, cwd, cliPath }) {
  projectDir = path.resolve(projectDir);
  const root = workspaceRoot(projectDir);
  const updatesDir = cliPath ? path.resolve(path.dirname(cliPath), '..') : null;
  const inputs = {
    format: FORMAT,
    args: args.join(' '),
    cwd: path.resolve(cwd || projectDir),
    projectDir,
    node: process.version,
    'expo-updates': updatesDir ? pkgVersion(updatesDir, 'expo-updates') : null,
    '@expo/fingerprint': updatesDir ? pkgVersion(updatesDir, '@expo/fingerprint') : null,
    expo: pkgVersion(projectDir, 'expo'),
  };
  for (const f of APP_FILES) inputs[`app:${f}`] = fileSig(path.join(projectDir, f));
  for (const f of fs.readdirSync(projectDir).filter(n => n.startsWith('.env')).sort()) inputs[`app:${f}`] = fileSig(path.join(projectDir, f));
  for (const f of configImports(projectDir)) inputs[`import:${path.relative(projectDir, f)}`] = fileSig(f);
  for (const f of ROOT_FILES) inputs[`root:${f}`] = fileSig(path.join(root, f));
  for (const dir of new Set([projectDir, root])) {
    for (const m of INSTALL_MARKERS) {
      try { inputs[`install:${path.relative(root, path.join(dir, m)) || '.'}`] = statSig(fs.lstatSync(path.join(dir, m), { bigint: true })); } catch { /* absent */ }
    }
  }
  for (const [k, v] of Object.entries(keyedEnv(env))) inputs[`env:${k}`] = v;
  return inputs;
}

function cacheKey(inputs) { return sha256(JSON.stringify(inputs)); }

// The paths a fingerprint result depends on, with their signatures (empty for non-fingerprint policies).
// null when the output is not cacheable: not JSON, or a source changed while the command ran
// (`sinceNs`: when it started, minus a margin for coarse timestamps).
function validationSet(projectDir, stdout, sinceNs = null) {
  let parsed;
  try { parsed = JSON.parse(stdout); } catch { return null; }
  if (!parsed || typeof parsed !== 'object') return null;
  const sources = Array.isArray(parsed.fingerprintSources) ? parsed.fingerprintSources : [];
  const out = [];
  const newest = {};
  for (const s of sources) {
    if ((s.type === 'file' || s.type === 'dir') && typeof s.filePath === 'string') {
      const abs = path.resolve(projectDir, s.filePath);
      out.push({ p: s.filePath, sig: sourceSig(abs, newest) });
    }
  }
  if (sinceNs !== null && newest.ns !== undefined && newest.ns >= sinceNs) return null;
  return out;
}

function stillValid(projectDir, set) {
  for (const { p, sig } of set) {
    if (sourceSig(path.resolve(projectDir, p)) !== sig) return p;
  }
  return null;
}

function explainMiss(dir, inputs) {
  const prev = readJson(path.join(dir, 'last-inputs.json'));
  if (!prev) return 'no earlier entry';
  const changed = [];
  for (const k of new Set([...Object.keys(prev), ...Object.keys(inputs)])) if (prev[k] !== inputs[k]) changed.push(k);
  return changed.length ? `changed: ${changed.slice(0, 8).join(', ')}${changed.length > 8 ? ` (+${changed.length - 8})` : ''}` : 'same inputs, entry missing';
}

// mode: 'on' (use the cache), 'verify' (always run, compare with what the cache would have said).
async function cachedResolve({ cacheDir, projectDir, args, env, cwd, cliPath, mode, run }) {
  const dir = path.join(cacheDir, 'runtime');
  fs.mkdirSync(dir, { recursive: true });
  const inputs = keyInputs({ projectDir, args, env, cwd, cliPath });
  const key = cacheKey(inputs);
  const file = path.join(dir, `${key}.json`);
  const entry = readJson(file);
  let cached = null;
  let why = null;
  if (entry) {
    const bad = stillValid(projectDir, entry.validation || []);
    if (bad === null) cached = entry.stdout;
    else why = `fingerprint source changed: ${bad}`;
  } else {
    why = explainMiss(dir, inputs);
  }
  if (cached !== null && mode !== 'verify') return { stdout: cached, hit: true };

  const startNs = BigInt(Date.now() - Number(process.env.WSM_EAS_RACY_MS ?? 2000)) * 1000000n;
  const stdout = await run();
  try {   // a cache that cannot be written must not fail the build
    const validation = validationSet(projectDir, stdout, startNs);
    writeFileAtomic(path.join(dir, 'last-inputs.json'), JSON.stringify(inputs, null, 1));
    // inputs read again: a config or lockfile edited while the command ran is not cached under the old key
    if (validation && cacheKey(keyInputs({ projectDir, args, env, cwd, cliPath })) === key) {
      writeFileAtomic(file, JSON.stringify({ format: FORMAT, at: new Date().toISOString(), stdout, validation }));
      trim(dir);
    }
  } catch { /* next run misses */ }
  const result = { stdout, hit: false, why };
  if (mode === 'verify' && cached !== null) result.verified = cached === stdout;
  return result;
}

function trim(dir) {
  const files = fs.readdirSync(dir).filter(n => /^[0-9a-f]{64}\.json$/.test(n))
    .map(n => ({ n, m: fs.statSync(path.join(dir, n)).mtimeMs })).sort((a, b) => b.m - a.m);
  for (const f of files.slice(MAX_ENTRIES)) fs.rmSync(path.join(dir, f.n), { force: true });
}

module.exports = { cachedResolve, keyInputs, cacheKey, keyedEnv, validationSet, stillValid, configImports, workspaceRoot, VOLATILE_ENV };
