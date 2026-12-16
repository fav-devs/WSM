#!/usr/bin/env node
'use strict';
// wsm-eas: pre-stage tools for local EAS builds in the Mac guest (docs/eas-prestage.md).
// Also reachable as `wsmg eas ...`.

const fs = require('fs');
const path = require('path');
const c = require('./lib/common.cjs');

const USAGE = `wsm-eas <command> [options]

  env [--shell]               the environment MacBuild sets for eas (NODE_OPTIONS preload, caches on)
  easignore --app DIR         plan a .easignore for the app at DIR (dry run: lists what is excluded)
        [--root DIR] [--write] [--check] [--exclude-git] [--exclude RULE]... [--keep PATH]...
        [--force-exclude NAME]... [--eas-cli DIR] [--json] [--verbose]
        --write writes <root>/.easignore when every check passes; --check exits 1 if the file on disk
        differs from the plan (for CI)
  archive --out FILE [--root DIR] [--no-git] [--level N] [--verify] [--eas-cli DIR]
                              build the project archive the way the preload does (benchmarks, checks)
  rv-inputs --project DIR --platform ios|android [--workflow managed|generic]
                              print the runtime-version cache key inputs (what a change would invalidate)
  timings [LOG...] [--json]   durations from build logs (eas-cli and wsm-eas lines); no LOG: the cache's
                              own record (timings.jsonl)
  bench [--root DIR] [--eas-cli DIR] [--novcs] [--touch FILE]
                              time eas-cli's own archive step against the cache (cold, warm, and with
                              --touch: after setting FILE's mtime to now) on this repository, with a
                              throw-away cache; nothing in the repository changes except FILE's mtime
  cache [--clear]             cache location and size
`;

function parseArgs(argv) {
  const opts = { _: [] };
  const multi = new Set(['exclude', 'keep', 'force-exclude']);
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (!a.startsWith('--')) { opts._.push(a); continue; }
    const [k, inline] = a.slice(2).split(/=(.*)/s);
    const flag = ['novcs', 'write', 'check', 'exclude-git', 'json', 'no-git', 'verify', 'shell', 'clear', 'force', 'verbose'].includes(k);
    const v = flag ? true : inline !== undefined ? inline : argv[++i];
    if (v === undefined) die(`--${k} needs a value`);
    if (multi.has(k)) (opts[k] ||= []).push(v); else opts[k] = v;
  }
  return opts;
}

function die(msg, code = 2) { process.stderr.write(`wsm-eas: ${msg}\n`); process.exit(code); }

async function gitRoot(dir) {
  try { return (await c.git(dir, ['rev-parse', '--show-toplevel'])).trim(); } catch { return path.resolve(dir); }
}

// ---- env ---------------------------------------------------------------------------------------------

function cmdEnv(o) {
  const preload = path.join(__dirname, 'wsm-eas-preload.cjs');
  if (preload.includes('"')) die(`the payload path contains a double quote: ${preload}`, 1);
  const SELF = /(?:--require|-r)(?:=|\s+)(?:"[^"]*wsm-eas-preload\.cjs"|[^\s"]*wsm-eas-preload\.cjs)/g;
  const others = (process.env.NODE_OPTIONS || '').replace(SELF, '').replace(/\s+/g, ' ').trim();
  const vars = {
    // double quotes: Node's NODE_OPTIONS syntax for a path with spaces (~/Library/Application Support)
    NODE_OPTIONS: `${others ? others + ' ' : ''}--require="${preload}"`,
    WSM_EAS_ARCHIVE_CACHE: '1',
    WSM_EAS_RV_CACHE: '1',
  };
  for (const [k, v] of Object.entries(vars)) {
    process.stdout.write(o.shell ? `export ${k}='${v.replace(/'/g, "'\\''")}'\n` : `${k}=${v}\n`);
  }
}

// ---- easignore ---------------------------------------------------------------------------------------

async function cmdEasignore(o) {
  const E = require('./lib/easignore.cjs');
  if (!o.app) die('easignore: --app DIR is required');
  const appAbs = path.resolve(o.app);
  const root = path.resolve(o.root || await gitRoot(appAbs));
  const result = E.generate({
    root, appDir: appAbs, excludeGit: !!o['exclude-git'], extraExcludes: o.exclude || [],
    keepPaths: (o.keep || []).map(k => path.relative(root, path.resolve(root, k)).split(path.sep).join('/')),
    forceExclude: o['force-exclude'] || [],
  });
  const easCli = c.findEasCli(o['eas-cli']);
  let v = null;
  if (easCli) v = E.verify(result, easCli);
  const problems = [...result.problems, ...(v ? v.problems : [])];
  const target = path.join(root, '.easignore');
  const onDisk = fs.existsSync(target) ? fs.readFileSync(target, 'utf8') : null;

  if (o.json) {
    process.stdout.write(JSON.stringify({
      root, app: result.appDir, manager: result.manager,
      kept: [...result.keep.values()].map(k => ({ name: k.pkg.name, dir: k.pkg.dir, via: k.via })),
      keptWhole: result.keptWhole.map(({ pkg, ...k }) => k), excluded: result.excluded, problems,
      verified: !!v, ...(v ? { filesBefore: v.before, filesAfter: v.after, bytesRemoved: v.removedBytes, byRule: Object.fromEntries(v.byRule) } : {}),
      upToDate: onDisk === result.text,
    }, null, 2) + '\n');
  } else {
    const out = s => process.stdout.write(s + '\n');
    out(`app ${result.appDir} in a ${result.manager} workspace at ${root}`);
    out(`kept: ${result.keep.size} package(s) the app needs${result.keptWhole.length ? `, ${result.keptWhole.length} kept whole` : ''}`);
    for (const k of result.keep.values()) out(`  ${k.pkg.name.padEnd(32)} ${k.pkg.dir || '.'}${k.via.length ? `   via ${k.via.join(' > ')}` : ''}`);
    for (const k of result.keptWhole) out(`  ${k.name.padEnd(32)} ${k.dir}   kept whole: ${k.reason}`);
    out('excluded:');
    for (const e of result.excluded) out(`  ${e.kind.padEnd(8)} ${e.path}${e.name ? ` (${e.name})` : ''}   ${e.reason}`);
    if (v) {
      out(`eas-cli would copy ${v.after} files instead of ${v.before} (${v.removedFiles.length} files, ${c.fmtBytes(v.removedBytes)} fewer):`);
      for (const [k, n] of v.byRule) out(`  ${String(n).padStart(6)}  ${k}`);
      if (o.verbose) for (const p of v.removedFiles) out(`    - ${p}`);
    } else {
      out('not checked against eas-cli\'s matcher (eas-cli not found: pass --eas-cli DIR or put eas on PATH)');
    }
    out(onDisk === null ? '.easignore: none yet' : onDisk === result.text ? '.easignore: up to date' : '.easignore: differs from this plan');
    for (const p of problems) out(`PROBLEM: ${p}`);
  }
  if (problems.length) process.exit(1);
  if (o.check && onDisk !== result.text) { process.stderr.write('wsm-eas: .easignore is missing or out of date (run with --write)\n'); process.exit(1); }
  if (o.write) {
    if (!v && !o.force) die('easignore --write needs eas-cli to check the result (or --force)', 1);
    if (onDisk !== null && !onDisk.startsWith('# Generated by `wsmg eas easignore`') && !o.force) die(`${target} exists and was not generated here; move it away or pass --force`, 1);
    c.writeFileAtomic(target, result.text);
    process.stderr.write(`wrote ${target}\n`);
  }
}

// ---- archive -----------------------------------------------------------------------------------------

async function cmdArchive(o) {
  const A = require('./lib/archive.cjs');
  if (!o.out) die('archive: --out FILE is required');
  const root = path.resolve(o.root || await gitRoot(process.cwd()));
  const easCli = c.findEasCli(o['eas-cli']);
  const ignored = easCli ? await A.easIgnoreMatcher(easCli, root) : await A.gitIgnoreMatcher(root);
  if (!easCli) c.log('eas-cli not found: using git\'s matcher, which differs from eas-cli in corner cases');
  let includeGit = !o['no-git'];
  if (includeGit && easCli && fs.existsSync(path.join(root, '.easignore'))) {
    const { Ignore } = require(path.join(easCli, 'build', 'vcs', 'local.js'));
    includeGit = !(await Ignore.createForCheckingAsync(root)).ignores('.git');
  }
  const stats = await A.buildArchive({
    root, outFile: path.resolve(o.out), cacheDir: c.projectCacheDir(root), ignored, includeGit,
    easignorePath: path.join(root, '.easignore'), level: o.level !== undefined ? Number(o.level) : 1, verify: !!o.verify,
  });
  c.log(A.summary(stats));
  c.recordTiming({ kind: 'archive', root, cli: true, ...stats });
}

// ---- rv-inputs ---------------------------------------------------------------------------------------

function cmdRvInputs(o) {
  const R = require('./lib/runtime.cjs');
  if (!o.project || !o.platform) die('rv-inputs: --project DIR and --platform are required');
  let cliPath = null;
  try { cliPath = require.resolve('expo-updates/bin/cli', { paths: [path.resolve(o.project)] }); } catch { /* none */ }
  const args = ['runtimeversion:resolve', '--platform', o.platform, '--workflow', o.workflow || 'managed'];
  const inputs = R.keyInputs({ projectDir: o.project, args, env: process.env, cwd: o.project, cliPath });
  process.stdout.write(JSON.stringify({ key: R.cacheKey(inputs), inputs }, null, 2) + '\n');
}

// ---- timings -----------------------------------------------------------------------------------------

function parseDuration(s) {
  let ms = 0; let any = false;
  for (const m of s.matchAll(/(\d+(?:\.\d+)?)\s*(h|ms|m|s)\b/g)) {
    any = true;
    const n = Number(m[1]);
    ms += m[2] === 'h' ? n * 3600000 : m[2] === 'm' ? n * 60000 : m[2] === 's' ? n * 1000 : n;
  }
  return any ? ms : null;
}

// Reads eas-cli and wsm-eas lines from build logs (ANSI colours and timestamps prefixes are fine).
function parseLog(text) {
  const rows = [];
  for (const raw of text.split(/\r?\n|\r/)) {
    const line = raw.replace(/\x1b\[[0-9;]*[A-Za-z]/g, '');
    let m = line.match(/Compressed project files\s+(.+?)\s+\(([^)]+)\)(.*)$/);
    if (m) { rows.push({ step: 'compress', ms: parseDuration(m[1]), size: m[2], cached: /wsm-eas cache/.test(m[3]) }); continue; }
    m = line.match(/\[wsm-eas\] runtimeversion:resolve (.*?): (cached|ran)\b.* in ([\d.]+m?s)/);
    if (m) { rows.push({ step: 'runtimeversion', ms: parseDuration(m[3]), cached: m[2] === 'cached', args: m[1] }); continue; }
    m = line.match(/\[wsm-eas\] archive (reused|assembled): (\d+)\/(\d+) chunks reused.*total ([\d.]+m?s)/);
    if (m) { rows.push({ step: 'archive-detail', ms: parseDuration(m[4]), archive: m[1], reused: Number(m[2]), chunks: Number(m[3]), git: /\.git cached/.test(line) ? 'cached' : /\.git cloned/.test(line) ? 'cloned' : 'none' }); continue; }
    m = line.match(/\[wsm-eas\] (archive cache not used|runtimeversion cache not used) \((.*)\)/);
    if (m) rows.push({ step: 'fallback', what: m[1], why: m[2] });
  }
  return rows;
}

function cmdTimings(o) {
  let rows = [];
  if (o._.length) {
    for (const f of o._) rows.push(...parseLog(fs.readFileSync(f, 'utf8')).map(r => ({ file: f, ...r })));
  } else {
    const f = path.join(c.cacheRoot(), 'timings.jsonl');
    if (!fs.existsSync(f)) die(`no ${f} yet`, 1);
    for (const l of fs.readFileSync(f, 'utf8').split('\n').filter(Boolean)) {
      const j = JSON.parse(l);
      if (j.kind === 'archive' && j.timings) rows.push({ t: j.t, step: 'archive', ms: j.timings.total, archive: j.archive, reused: j.chunksReused, chunks: j.chunks, git: j.git ? (j.git.hit ? 'cached' : 'cloned') : 'none' });
      else if (j.kind === 'runtimeversion') rows.push({ t: j.t, step: 'runtimeversion', ms: j.ms, cached: j.hit, why: j.why, verified: j.verified });
      else if (j.fallback) rows.push({ t: j.t, step: 'fallback', what: j.kind, why: j.fallback });
    }
  }
  if (o.json) { process.stdout.write(JSON.stringify(rows, null, 2) + '\n'); return; }
  for (const r of rows) {
    const where = r.file ? `${path.basename(r.file)}: ` : r.t ? `${r.t} ` : '';
    const ms = r.ms === null || r.ms === undefined ? '' : c.fmtMs(r.ms).padStart(7);
    const extra = r.step === 'compress' ? `${r.size}${r.cached ? ', wsm-eas cache' : ', eas-cli'}`
      : r.step === 'runtimeversion' ? `${r.cached ? 'cached' : 'ran'}${r.why ? ` (${r.why})` : ''}${r.verified === false ? ' VERIFY MISMATCH' : r.verified ? ' verified' : ''}`
        : r.step === 'fallback' ? `${r.what}: ${r.why}`
          : `${r.archive}, ${r.reused}/${r.chunks} chunks reused, .git ${r.git}`;
    process.stdout.write(`${where}${r.step.padEnd(15)} ${ms}  ${extra}\n`);
  }
  const sum = (step, pred = () => true) => {
    const l = rows.filter(r => r.step === step && r.ms != null && pred(r)).map(r => r.ms);
    return l.length ? `${l.length} run(s), median ${c.fmtMs(l.sort((a, b) => a - b)[Math.floor(l.length / 2)])}` : null;
  };
  const lines = [
    ['compress (eas-cli)', sum('compress', r => !r.cached)], ['compress (cache)', sum('compress', r => r.cached)],
    ['archive', sum('archive')], ['runtimeversion ran', sum('runtimeversion', r => !r.cached)], ['runtimeversion cached', sum('runtimeversion', r => r.cached)],
  ].filter(([, v]) => v);
  if (lines.length) { process.stdout.write('\n'); for (const [k, v] of lines) process.stdout.write(`${k.padEnd(22)} ${v}\n`); }
}

// ---- bench ---------------------------------------------------------------------------------------

async function cmdBench(o) {
  const os = require('os');
  const A = require('./lib/archive.cjs');
  const easCli = c.findEasCli(o['eas-cli']);
  if (!easCli) die('bench needs eas-cli (--eas-cli DIR or eas on PATH)', 1);
  const root = path.resolve(o.root || await gitRoot(process.cwd()));
  const mode = o.novcs ? 'novcs' : 'git';
  const rows = [];
  const time = async (label, fn) => { const t = Date.now(); const r = await fn(); rows.push([label, Date.now() - t, r]); return r; };
  const { makeProjectTarballAsync } = require(path.join(easCli, 'build', 'build', 'utils', 'repository.js'));
  const Client = require(path.join(easCli, 'build', 'vcs', 'clients', mode === 'git' ? 'git.js' : 'noVcs.js')).default;
  const client = mode === 'git' ? new Client({ requireCommit: false, maybeCwdOverride: root }) : new Client({ cwdOverride: root });
  const ref = await time(`eas-cli ${require(path.join(easCli, 'package.json')).version} makeProjectTarballAsync (${mode})`, () => makeProjectTarballAsync(client));
  const refSize = ref.size;
  fs.rmSync(ref.path, { force: true });
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'wsm-eas-bench-'));
  try {
    const { Ignore } = require(path.join(easCli, 'build', 'vcs', 'local.js'));
    const includeGit = mode === 'git' && !(fs.existsSync(path.join(root, '.easignore')) && (await Ignore.createForCheckingAsync(root)).ignores('.git'));
    const once = async label => {
      const ignored = await A.easIgnoreMatcher(easCli, root);
      const out = path.join(tmp, 'out.tar.gz');
      const st = await time(label, () => A.buildArchive({ root, outFile: out, cacheDir: path.join(tmp, 'cache'), ignored, includeGit, easignorePath: path.join(root, '.easignore'), level: Number(o.level ?? 1) }));
      fs.rmSync(out, { force: true });
      return st;
    };
    await once('cache, cold');
    await once('cache, warm (no change)');
    if (o.touch) {
      const f = path.resolve(root, o.touch);
      const now = new Date(); fs.utimesSync(f, now, now);
      await new Promise(r => setTimeout(r, Number(process.env.WSM_EAS_RACY_MS ?? 2000) + 100));
      await once(`cache, ${path.relative(root, f)} touched`);
    }
  } finally { fs.rmSync(tmp, { recursive: true, force: true }); }
  for (const [label, ms, r] of rows) {
    const extra = r && r.chunks !== undefined ? `${r.chunksReused}/${r.chunks} chunks reused, .git ${r.git ? (r.git.hit ? 'cached' : 'cloned') : 'none'}, ${c.fmtBytes(r.size)}`
      : `${c.fmtBytes(refSize)}`;
    process.stdout.write(`${label.padEnd(58)} ${c.fmtMs(ms).padStart(8)}   ${extra}\n`);
  }
}

// ---- cache -------------------------------------------------------------------------------------------

function cmdCache(o) {
  const root = c.cacheRoot();
  if (o.clear) { fs.rmSync(root, { recursive: true, force: true }); process.stdout.write(`removed ${root}\n`); return; }
  let bytes = 0; let files = 0;
  const walk = d => { for (const e of fs.readdirSync(d, { withFileTypes: true })) { const p = path.join(d, e.name); if (e.isDirectory()) walk(p); else { files++; bytes += fs.statSync(p).size; } } };
  if (fs.existsSync(root)) walk(root);
  process.stdout.write(`${root}: ${files} files, ${c.fmtBytes(bytes)}\n`);
}

async function main() {
  const [cmd, ...rest] = process.argv.slice(2);
  const o = parseArgs(rest);
  switch (cmd) {
    case 'env': return cmdEnv(o);
    case 'easignore': return cmdEasignore(o);
    case 'archive': return cmdArchive(o);
    case 'rv-inputs': return cmdRvInputs(o);
    case 'timings': return cmdTimings(o);
    case 'cache': return cmdCache(o);
    case 'bench': return cmdBench(o);
    case undefined: case 'help': case '-h': case '--help': process.stdout.write(USAGE); return undefined;
    default: return die(`unknown command '${cmd}'\n${USAGE}`);
  }
}

if (require.main === module) main().catch(e => die(e.stack || e.message, 1));
module.exports = { parseLog, parseDuration };
