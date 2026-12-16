#!/usr/bin/env node
'use strict';
// EAS pre-stage caches and .easignore generator (src/wsm-guest/eas, docs/eas-prestage.md).
//
//   node tests/guest/eas/test_eas_prestage.cjs <repo root> <tmp dir>
//
// Offline (always): the tar writer and multi-member gzip read back by the system tar the way
// @expo/build-tools unpacks them; chunk reuse, invalidation and racy files; the .git part per HEAD;
// the runtime-version cache (fake expo-updates CLI); the workspace graph, import checks and
// .gitignore rewriting of the .easignore generator; the preload hooks (fake eas-cli); log parsing.
// With EAS_CLI_DIR=<installed eas-cli package> also: the archive is equivalent to eas-cli's own
// (git mode, NoVcs mode, with a generated .easignore), the preload works inside the real eas-cli,
// and the .easignore plan is checked with eas-cli's matcher.

const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');
const { execFileSync, spawnSync } = require('child_process');

const ROOT = path.resolve(process.argv[2] || path.join(__dirname, '..', '..', '..'));
const TMP = path.resolve(process.argv[3] || fs.mkdtempSync(path.join(os.tmpdir(), 'wsm-eas-')));
const T = path.join(TMP, 'eas-prestage');
fs.rmSync(T, { recursive: true, force: true });
fs.mkdirSync(T, { recursive: true });
const EAS = path.join(ROOT, 'src', 'wsm-guest', 'eas');
const { make } = require('./make-fixture.cjs');

// isolation: no user git config, own cache, quiet logs, no racy window unless a test sets one
process.env.HOME = path.join(T, 'home');
fs.mkdirSync(process.env.HOME, { recursive: true });
process.env.GIT_CONFIG_NOSYSTEM = '1';
process.env.WSM_EAS_CACHE_DIR = path.join(T, 'cache');
process.env.WSM_EAS_QUIET = '1';
process.env.WSM_EAS_RACY_MS = '0';
delete process.env.NODE_OPTIONS;

const A = require(path.join(EAS, 'lib', 'archive.cjs'));
const R = require(path.join(EAS, 'lib', 'runtime.cjs'));
const E = require(path.join(EAS, 'lib', 'easignore.cjs'));
const C = require(path.join(EAS, 'lib', 'common.cjs'));
const CLI = require(path.join(EAS, 'wsm-eas.cjs'));
const EAS_CLI = process.env.EAS_CLI_DIR ? path.resolve(process.env.EAS_CLI_DIR) : null;

// GNU tar takes `C:\...` in -f for host:path (a remote archive) unless --force-local; bsdtar (macOS, Windows'
// tar.exe) has no such option. Only matters on Windows, where these tests (of macOS guest code: symlinks,
// executable bits) are not meant to run anyway: skipped there unless WSM_EAS_TEST_WIN32=1.
if (process.platform === 'win32' && process.env.WSM_EAS_TEST_WIN32 !== '1') {
  console.log('# SKIP EAS pre-stage tests on Windows (macOS guest code; run them on the Mac or Linux, or set WSM_EAS_TEST_WIN32=1)');
  process.exit(0);
}
const GNU_TAR = /GNU tar/.test(spawnSync('tar', ['--version'], { encoding: 'utf8' }).stdout || '');

let fails = 0;
let count = 0;
function check(cond, what, detail) {
  count++;
  console.log(`${cond ? 'ok' : 'not ok'} ${count} - ${what}`);
  if (!cond) { fails++; if (detail !== undefined) console.log(`  # ${typeof detail === 'string' ? detail : JSON.stringify(detail).slice(0, 2000)}`); }
}

function extract(tgz, dir) {
  fs.rmSync(dir, { recursive: true, force: true });
  fs.mkdirSync(dir, { recursive: true });
  // exactly what @expo/build-tools does (common/projectSources.js unpackTarGzAsync)
  execFileSync('tar', [...(GNU_TAR ? ['--force-local'] : []), '-C', dir, '--strip-components', '1', '-zxf', tgz]);
  if (process.platform !== 'win32') execFileSync('chmod', ['-R', 'u+rwX', dir]);
  return dir;
}

// File names as NFC. macOS tar (libarchive) writes the names it extracts in NFD ("ü" as u + combining
// diaeresis), also a symlink's target, while the fixture and git have them in NFC. APFS finds a file by either
// form, but readdir/readlink return what is stored, so names are compared in one form.
const nfc = s => s.normalize('NFC');

// rel -> "type mode content" (mode: the executable bits only; build-tools normalises the rest)
function tree(dir, { skipGit = true } = {}) {
  const out = new Map();
  const visit = rel => {
    for (const n of fs.readdirSync(path.join(dir, rel))) {
      const r = rel ? `${rel}/${n}` : n;
      if (skipGit && r === '.git') continue;
      const p = path.join(dir, r);
      const k = nfc(r);
      const st = fs.lstatSync(p);
      if (st.isDirectory()) { out.set(k, 'dir'); visit(r); }
      else if (st.isSymbolicLink()) out.set(k, `link ${nfc(fs.readlinkSync(p))}`);
      else out.set(k, `file ${(st.mode & 0o111).toString(8)} ${crypto.createHash('sha256').update(fs.readFileSync(p)).digest('hex').slice(0, 16)}`);
    }
  };
  visit('');
  return out;
}

function diffTrees(a, b) {
  const d = [];
  for (const [k, v] of a) if (b.get(k) !== v) d.push(`${k}: ${v} | ${b.get(k) ?? 'missing'}`);
  for (const k of b.keys()) if (!a.has(k)) d.push(`${k}: missing | ${b.get(k)}`);
  return d;
}

function gitFacts(dir) {
  if (!fs.existsSync(path.join(dir, '.git'))) return null;
  const g = (...a) => spawnSync('git', a, { cwd: dir, encoding: 'utf8' }).stdout.trim();
  return { head: g('rev-parse', 'HEAD'), tree: g('rev-parse', 'HEAD^{tree}'), ref: g('symbolic-ref', '-q', 'HEAD'),
    shallow: fs.existsSync(path.join(dir, '.git', 'shallow')), url: g('config', 'remote.origin.url'), fsck: spawnSync('git', ['fsck', '--no-progress'], { cwd: dir }).status };
}

const gitIn = (dir, ...a) => execFileSync('git', a, { cwd: dir, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] });

async function archiveWith(fx, out, extra = {}) {
  const ignored = extra.ignored || (EAS_CLI ? await A.easIgnoreMatcher(EAS_CLI, fx) : await A.gitIgnoreMatcher(fx));
  return A.buildArchive({ root: fx, outFile: out, cacheDir: C.projectCacheDir(fx), ignored, includeGit: true, easignorePath: path.join(fx, '.easignore'), level: 1, ...extra });
}

// ---- tar writer ------------------------------------------------------------------------------------

async function testTar() {
  const tar = require(path.join(EAS, 'lib', 'tar.cjs'));
  const long = 'project/' + 'x'.repeat(150) + '/f.txt';
  const h = tar.header({ name: long, type: 'file', mode: 0o644, size: 3, mtime: 1 });
  check(h.length === 1536 && h[156 + 0] === 'x'.charCodeAt(0), 'long name: pax header, then the entry');
  const f1 = path.join(T, 'tar-src.txt');
  fs.writeFileSync(f1, 'abc');
  const g1 = path.join(T, 'm1.gz');
  const g2 = path.join(T, 'm2.gz');
  await tar.writeChunk(g1, [{ name: 'project', type: 'dir', mode: 0o755, mtime: 1 }, { name: long, type: 'file', mode: 0o755, size: 3, mtime: 1, src: f1 }], 6);
  await tar.writeChunk(g2, [{ name: 'project/ünï.txt', type: 'file', mode: 0o644, size: 3, mtime: 1, src: f1 }, { name: 'project/l', type: 'symlink', mode: 0o777, linkname: 'ünï.txt' }], 0);
  const whole = path.join(T, 'whole.tar.gz');
  fs.writeFileSync(whole, Buffer.concat([fs.readFileSync(g1), fs.readFileSync(g2), tar.endMember()]));
  const out = extract(whole, path.join(T, 'tar-x'));
  check(fs.readFileSync(path.join(out, 'x'.repeat(150), 'f.txt'), 'utf8') === 'abc', 'concatenated gzip members: first member read');
  check(fs.readFileSync(path.join(out, 'ünï.txt'), 'utf8') === 'abc' && nfc(fs.readlinkSync(path.join(out, 'l'))) === 'ünï.txt', 'second member: non-ASCII name and symlink');
  check((fs.statSync(path.join(out, 'x'.repeat(150), 'f.txt')).mode & 0o111) !== 0, 'executable bit kept');
  const z = require('zlib').gunzipSync(fs.readFileSync(whole));
  check(z.length % 512 === 0 && z.subarray(-1024).every(b => b === 0), "Node's gunzip reads every member; archive ends with two zero blocks");
  fs.writeFileSync(f1, 'abcd');
  let code = null;
  try { await tar.writeChunk(path.join(T, 'm3.gz'), [{ name: 'project/a', type: 'file', mode: 0o644, size: 3, mtime: 1, src: f1 }], 1); } catch (e) { code = e.code; }
  check(code === 'WSM_FILE_CHANGED', 'a file that changed size since the scan is an error, not a short entry');
}

// ---- archive cache ---------------------------------------------------------------------------------

async function testArchiveCache() {
  const fx = make({ dir: path.join(T, 'fx-cache'), manager: 'pnpm', scale: 40, blobs: 3, blobKb: 32, commits: 1 });
  const out1 = path.join(T, 'a1.tar.gz');
  const s1 = await archiveWith(fx, out1);
  check(s1.archive === 'assembled' && s1.chunksBuilt === s1.chunks && s1.git && !s1.git.hit, 'cold: every chunk built, .git cloned', s1);
  const x1 = extract(out1, path.join(T, 'x1'));
  const facts = gitFacts(x1);
  check(facts && facts.head === gitIn(fx, 'rev-parse', 'HEAD').trim() && facts.shallow && facts.url === `file://${gitIn(fx, 'rev-parse', '--show-toplevel').trim()}` && facts.fsck === 0,
    'the archive holds a shallow clone of HEAD, origin = git\'s top level (as eas-cli\'s does)', facts);
  check(fs.existsSync(path.join(x1, 'apps/mobile/src/untracked.ts')), 'untracked, not ignored file is in the archive (eas-cli copies the working tree)');
  // (eas-cli's matcher leaves an empty directory for a `dir/` rule; git's does not: only files are checked)
  check(!fs.existsSync(path.join(x1, 'debug.log')) && !fs.existsSync(path.join(x1, 'apps/mobile/.expo/state.json')), 'ignored files are not');
  check(fs.existsSync(path.join(x1, 'apps/mobile/debug.keystore')) && !fs.existsSync(path.join(x1, 'apps/mobile/release.keystore')), 'nested .gitignore with a negation');
  check(fs.readlinkSync(path.join(x1, 'apps/mobile/assets/link-to-index.ts')) === '../src/index.ts', 'symlink kept as a link');
  check(fs.existsSync(path.join(x1, 'apps/mobile/assets/empty-dir')), 'empty directory kept');
  check(!fs.existsSync(path.join(x1, 'node_modules')) && !fs.existsSync(path.join(x1, 'apps/mobile/node_modules')), 'node_modules never');

  const out2 = path.join(T, 'a2.tar.gz');
  const s2 = await archiveWith(fx, out2);
  check(s2.archive === 'reused' && s2.chunksBuilt === 0 && s2.git.hit, 'warm, nothing changed: previous archive reused', s2);
  check(fs.statSync(out2).size === fs.statSync(out1).size, 'reused archive has the same size');
  fs.rmSync(out2);   // the build plugin deletes its archive; the cache keeps its own link
  check(fs.existsSync(path.join(C.projectCacheDir(fx), 'last.tar.gz')), 'deleting the handed-out archive leaves the cache intact');

  fs.appendFileSync(path.join(fx, 'apps/mobile/src/gen/mod7.ts'), '// edit\n');
  fs.writeFileSync(path.join(fx, 'apps/mobile/src/new-file.ts'), 'export {}\n');
  fs.rmSync(path.join(fx, 'packages/utils/src/gen/mod3.ts'));
  const out3 = path.join(T, 'a3.tar.gz');
  const s3 = await archiveWith(fx, out3);
  check(s3.archive === 'assembled' && s3.chunksBuilt >= 1 && s3.chunksBuilt <= 6 && s3.chunksReused >= s3.chunks - 6 && s3.git.hit,
    `edit + add + delete: only the touched chunks rebuilt (${s3.chunksBuilt}/${s3.chunks})`, s3);
  const x3 = extract(out3, path.join(T, 'x3'));
  check(fs.readFileSync(path.join(x3, 'apps/mobile/src/gen/mod7.ts'), 'utf8').endsWith('// edit\n') && fs.existsSync(path.join(x3, 'apps/mobile/src/new-file.ts'))
    && !fs.existsSync(path.join(x3, 'packages/utils/src/gen/mod3.ts')), 'the rebuilt archive has the edit, the new file, and not the deleted one');
  const ref = tree(fx);
  for (const k of [...ref.keys()]) if (/(^|\/)(node_modules|\.expo)(\/|$)|\.log$|release\.keystore$|^apps\/mobile\/build\/|^apps\/mobile\/build$|^dist(\/|$)/.test(k)) ref.delete(k);
  const noDirs = m => new Map([...m].filter(([, v]) => v !== 'dir'));
  check(diffTrees(noDirs(ref), noDirs(tree(x3))).length === 0, 'archive files equal the working tree minus ignored paths', diffTrees(noDirs(ref), noDirs(tree(x3))).slice(0, 10));
  check(!fs.existsSync(path.join(x3, 'dist/bundle.js')), 'a tracked file that .gitignore matches is left out (as eas-cli does: it filters the working tree)');

  fs.writeFileSync(path.join(fx, 'README.md'), '# acme 2\n');
  gitIn(fx, 'commit', '-qam', 'second');
  const s4 = await archiveWith(fx, path.join(T, 'a4.tar.gz'));
  check(!s4.git.hit && s4.chunksBuilt <= 3, 'new commit: .git cloned again, working-tree chunks mostly reused', s4);
  check(gitFacts(extract(path.join(T, 'a4.tar.gz'), path.join(T, 'x4'))).head === gitIn(fx, 'rev-parse', 'HEAD').trim(), '.git part follows HEAD');

  const s5 = await archiveWith(fx, path.join(T, 'a5.tar.gz'), { verify: true });
  check(s5.chunksBuilt === s5.chunks, 'verify mode keys chunks on contents (own cache entries)');
  const s6 = await archiveWith(fx, path.join(T, 'a6.tar.gz'), { verify: true });
  check(s6.chunksBuilt === 0, 'verify mode reuses its own entries when contents are unchanged', s6);

  process.env.WSM_EAS_RACY_MS = '3600000';
  delete require.cache[require.resolve(path.join(EAS, 'lib', 'archive.cjs'))];
  const A2 = require(path.join(EAS, 'lib', 'archive.cjs'));
  const s7 = await A2.buildArchive({ root: fx, outFile: path.join(T, 'a7.tar.gz'), cacheDir: C.projectCacheDir(fx), ignored: await A.gitIgnoreMatcher(fx), includeGit: false, level: 1 });
  check(s7.racy === s7.chunks && s7.archive === 'assembled', 'files changed within the racy window are archived but not cached', s7);
  process.env.WSM_EAS_RACY_MS = '0';

  const cache = C.projectCacheDir(fx);
  const old = new Date(Date.now() - 3600 * 1000);
  for (const sub of ['chunks', 'git']) for (const n of fs.readdirSync(path.join(cache, sub))) fs.utimesSync(path.join(cache, sub, n), old, old);
  const before = fs.readdirSync(path.join(cache, 'chunks')).length;
  fs.appendFileSync(path.join(fx, 'apps/web/src/gen/mod1.ts'), '// gc\n');
  await archiveWith(fx, path.join(T, 'a8.tar.gz'));
  const hist = JSON.parse(fs.readFileSync(path.join(cache, 'history.json'), 'utf8'));
  const used = new Set(hist.flatMap(h => h.members));
  const onDisk = fs.readdirSync(path.join(cache, 'chunks')).map(n => n.replace(/\.gz$/, ''));
  check(hist.length <= 3 && onDisk.every(k => used.has(k)) && onDisk.length < before, 'gc keeps only chunks of the last three archives', { before, after: onDisk.length });
  const fresh = path.join(cache, 'chunks', `${'f'.repeat(64)}.gz`);
  fs.writeFileSync(fresh, 'x');
  fs.appendFileSync(path.join(fx, 'apps/web/src/gen/mod2.ts'), '// gc\n');
  await archiveWith(fx, path.join(T, 'a9.tar.gz'));
  check(fs.existsSync(fresh), 'gc leaves members written in the last 15 minutes (a concurrent build may need them)');
  check(fs.readdirSync(cache).every(n => !/^run-|\.tmp$/.test(n)), 'no temp files left behind');
}

// ---- runtime-version cache ---------------------------------------------------------------------------

async function testRuntime() {
  const fx = make({ dir: path.join(T, 'fx-rv'), manager: 'pnpm', scale: 3, blobs: 0 });
  const app = path.join(fx, 'apps/mobile');
  const cli = path.join(app, 'node_modules/expo-updates/bin/cli.js');
  const counter = path.join(T, 'rv-count');
  fs.writeFileSync(counter, '');
  const args = ['runtimeversion:resolve', '--platform', 'ios', '--workflow', 'managed'];
  const runs = () => fs.readFileSync(counter, 'utf8').length;
  const env = { PATH: process.env.PATH, HOME: process.env.HOME, FAKE_RV_COUNTER: counter, APP_VARIANT: 'prod', PWD: '/a' };
  const once = (e = env, mode = 'on') => R.cachedResolve({
    cacheDir: C.projectCacheDir(app), projectDir: app, args, env: e, cwd: app, cliPath: cli, mode,
    run: async () => execFileSync(process.execPath, [cli, ...args], { cwd: app, env: e, encoding: 'utf8' }),
  });
  const r1 = await once();
  check(!r1.hit && runs() === 1 && JSON.parse(r1.stdout).runtimeVersion, 'first run: the command runs');
  const r2 = await once({ ...env, PWD: '/b', TERM_SESSION_ID: 'x' });
  check(r2.hit && runs() === 1 && r2.stdout === r1.stdout, 'same inputs (only volatile env changed): cached answer, command not run');
  const r3 = await once({ ...env, APP_VARIANT: 'staging' });
  check(!r3.hit && /env:APP_VARIANT/.test(r3.why) && runs() === 2, 'an app env variable changed: runs again and says why', r3.why);
  await once();   // back to prod: cached entry
  check(runs() === 2, 'the earlier entry is still there');
  fs.appendFileSync(path.join(app, 'src/gen/mod1.ts'), '// x\n');
  const r5 = await once();
  check(!r5.hit && /fingerprint source changed: src\/gen/.test(r5.why || ''), 'a file inside a fingerprint dir source changed: runs again', r5.why);
  // a source that is a symlink (pnpm node_modules/<pkg>) is checked through the link
  const store = path.join(fx, 'store-pkg');
  fs.mkdirSync(path.join(store, 'ios'), { recursive: true });
  fs.writeFileSync(path.join(store, 'ios', 'Mod.podspec'), 'a');
  fs.rmSync(path.join(app, 'src/gen'), { recursive: true });
  fs.symlinkSync(store, path.join(app, 'src/gen'));
  await once();
  check((await once()).hit, 'symlinked dir source: cached once seen');
  fs.appendFileSync(path.join(store, 'ios', 'Mod.podspec'), 'b');
  const rl = await once();
  check(!rl.hit && /src\/gen/.test(rl.why || ''), 'a change behind a symlinked dir source is seen', rl.why);
  const j = JSON.parse(fs.readFileSync(path.join(app, 'app.json'), 'utf8')); j.expo.version = '1.0.1';
  fs.writeFileSync(path.join(app, 'app.json'), JSON.stringify(j));
  const r6 = await once();
  check(!r6.hit && /app:app\.json/.test(r6.why) && JSON.parse(r6.stdout).runtimeVersion !== JSON.parse(r5.stdout).runtimeVersion, 'app.json changed: runs again, new answer');
  fs.writeFileSync(path.join(app, '.env.production'), 'EXPO_PUBLIC_X=1\n');
  check(!(await once()).hit, '.env file added: runs again');
  fs.writeFileSync(path.join(app, 'variant.js'), 'module.exports = "a";\n');
  fs.writeFileSync(path.join(app, 'app.config.js'), "const v = require('./variant');\nmodule.exports = ({ config }) => config;\n");
  await once();
  check((await once()).hit, 'app.config.js: cached once seen');
  fs.writeFileSync(path.join(app, 'variant.js'), 'module.exports = "b";\n');
  const r9 = await once();
  check(!r9.hit && /import:variant\.js/.test(r9.why), 'a file app.config.js requires changed: runs again', r9.why);
  fs.writeFileSync(path.join(fx, 'pnpm-lock.yaml'), "lockfileVersion: '9.0'\n# changed\n");
  check(!(await once()).hit, 'lockfile changed: runs again');
  const before = runs();
  const rv = await once(env, 'verify');
  check(runs() === before + 1 && rv.verified === true, 'verify mode always runs the command and reports agreement');
  const stored = fs.readdirSync(path.join(C.projectCacheDir(app), 'runtime')).filter(n => n.endsWith('.json'));
  const blob = stored.map(n => fs.readFileSync(path.join(C.projectCacheDir(app), 'runtime', n), 'utf8')).join('');
  check(!blob.includes('staging') && !blob.includes(counter), 'the cache stores no environment values');
  const bad = await R.cachedResolve({ cacheDir: C.projectCacheDir(app), projectDir: app, args: [...args, '--x'], env, cwd: app, cliPath: cli, mode: 'on', run: async () => 'not json' });
  const bad2 = await R.cachedResolve({ cacheDir: C.projectCacheDir(app), projectDir: app, args: [...args, '--x'], env, cwd: app, cliPath: cli, mode: 'on', run: async () => 'not json 2' });
  check(!bad.hit && !bad2.hit && bad2.stdout === 'not json 2', 'output that is not JSON is never cached');
}

// ---- .easignore generator ----------------------------------------------------------------------------

function testEasignore() {
  check(E.rewriteRule('build/', 'apps/mobile') === '/apps/mobile/**/build/', 'rule without a slash applies at any depth below its directory');
  check(E.rewriteRule('/out', 'apps/mobile') === '/apps/mobile/out' && E.rewriteRule('a/b', 'x') === '/x/a/b', 'rule with a slash is anchored to its directory');
  check(E.rewriteRule('!debug.keystore', 'apps/mobile') === '!/apps/mobile/**/debug.keystore', 'negation kept');
  check(E.rewriteRule('# c', 'x') === null && E.rewriteRule('   ', 'x') === null && E.rewriteRule('*.log', '') === '*.log', 'comments, blanks, root rules');
  check(JSON.stringify(E.pnpmPatterns("packages:\n  - 'apps/*'\n  - packages/** # c\nother: 1\n")) === '["apps/*","packages/**"]', 'pnpm-workspace.yaml packages list');
  check(E.globToRegex('packages/**').test('packages/a/b') && !E.globToRegex('apps/*').test('apps/a/b') && E.globToRegex('apps/*').test('apps/a'), 'workspace globs');
  check(E.bareName('@acme/ui/button') === '@acme/ui' && E.bareName('react-native/Libraries') === 'react-native' && E.bareName('node:fs') === null && E.bareName('fs') === null && E.bareName('@/x') === null, 'package names from import specifiers');

  for (const manager of ['pnpm', 'npm', 'bun']) {
    const fx = make({ dir: path.join(T, `fx-ei-${manager}`), manager, scale: 2, blobs: 1 });
    const r = E.generate({ root: fx, appDir: path.join(fx, 'apps/mobile') });
    const kept = [...r.keep.keys()].sort().join(',');
    check(kept === '@acme/mobile,@acme/tokens,@acme/ui,@acme/utils', `${manager}: kept = the app and its workspace dependencies, transitively`, kept);
    const ex = r.excluded.filter(e => e.kind === 'package').map(e => e.name).sort().join(',');
    check(ex === '@acme/web,@acme/web-only', `${manager}: other app and unused package excluded`, ex);
    check(r.keptWhole.some(k => k.name === '@acme/admin' && /postinstall/.test(k.reason)) && r.keptWhole.some(k => k.name === '@acme/cli' && /bin/.test(k.reason)),
      `${manager}: packages with install scripts or bin kept whole`);
    check(r.text.includes('/apps/web/*\n!/apps/web/package.json'), `${manager}: excluded package keeps its package.json (frozen-lockfile installs)`);
    check(/\n\/docs\/\n/.test(r.text) && /\n\/design\/\n/.test(r.text) && /\n\/media\/\n/.test(r.text) && /\*\.psd\n/.test(r.text) && r.text.includes('!/apps/mobile/**/*.psd'), `${manager}: docs/design/media excluded, media inside kept packages re-included`);
    check(r.text.includes('# from apps/mobile/.gitignore\n/apps/mobile/**/ios/\n') && r.text.includes('!/apps/mobile/**/debug.keystore'), `${manager}: nested .gitignore carried over`);
    check(r.problems.length === 0, `${manager}: no problems on a clean fixture`, r.problems);
  }
  const fx = path.join(T, 'fx-ei-pnpm');
  fs.appendFileSync(path.join(fx, 'apps/mobile/src/index.ts'), "import { x } from '@acme/web-only';\n");
  let r = E.generate({ root: fx, appDir: 'apps/mobile' });
  check(r.problems.some(p => /imports @acme\/web-only/.test(p)), 'undeclared import of an excluded workspace package is a problem', r.problems);
  execFileSync('git', ['checkout', '--', 'apps/mobile/src/index.ts'], { cwd: fx });
  fs.writeFileSync(path.join(fx, 'apps/mobile/src/reach.ts'), "export * from '../../web/src/index';\n");
  r = E.generate({ root: fx, appDir: 'apps/mobile' });
  check(r.problems.some(p => /reaches into excluded apps\/web/.test(p)), 'relative import into an excluded package is a problem', r.problems);
  r = E.generate({ root: fx, appDir: 'apps/mobile', keepPaths: ['apps/web'] });
  check(!r.problems.length && r.keptWhole.some(k => k.dir === 'apps/web'), '--keep resolves it');
  fs.rmSync(path.join(fx, 'apps/mobile/src/reach.ts'));
  fs.writeFileSync(path.join(fx, 'apps/mobile/tsconfig.json'), JSON.stringify({ compilerOptions: { paths: { '@docs/*': ['../../docs/*'] } } }));
  r = E.generate({ root: fx, appDir: 'apps/mobile' });
  check(r.problems.some(p => /tsconfig\.json: '\.\.\/\.\.\/docs\/\*' reaches into excluded docs/.test(p)), 'config path into an excluded directory is a problem', r.problems);
  fs.rmSync(path.join(fx, 'apps/mobile/tsconfig.json'));
  let threw = '';
  try { E.generate({ root: fx, appDir: 'docs' }); } catch (e) { threw = e.message; }
  check(/not a workspace package/.test(threw), 'an app dir that is not a workspace package is refused');
  r = E.generate({ root: fx, appDir: 'apps/mobile', excludeGit: true });
  check(r.text.includes('\n/.git\n'), '--exclude-git adds /.git');
}

// ---- log parsing -----------------------------------------------------------------------------------

function testTimings() {
  const log = [
    '\x1b[32m✔\x1b[39m Compressed project files 45s (139 MB)',
    '2026-12-15 10:00:01 ✔ Compressed project files 1m 2s (139 MB)',
    '[wsm-eas] archive reused: 96/96 chunks reused, 0 built, .git cached (40ms); 12900 files, 300 MB -> 140 MB; scan 610ms, chunks 120ms, assemble 30ms, total 790ms',
    '✔ Compressed project files 790ms (140 MB) [wsm-eas cache]',
    '[wsm-eas] runtimeversion:resolve --platform ios --workflow managed: cached in 412ms',
    '[wsm-eas] runtimeversion:resolve --platform ios --workflow managed: ran (changed: app:app.json) in 12.4s',
    '[wsm-eas] archive cache not used (requireCommit is true in eas.json); eas-cli builds the archive itself',
  ].join('\n');
  const rows = CLI.parseLog(log);
  check(rows.length === 7, 'all known lines parsed', rows);
  check(rows[0].ms === 45000 && rows[1].ms === 62000 && !rows[0].cached, "eas-cli's duration format");
  check(rows[2].step === 'archive-detail' && rows[2].reused === 96 && rows[2].git === 'cached' && rows[3].cached && rows[3].ms === 790, 'wsm-eas archive lines');
  check(rows[4].cached && rows[4].ms === 412 && !rows[5].cached && rows[5].ms === 12400, 'runtimeversion lines');
  check(rows[6].step === 'fallback', 'fallback lines');
}

// ---- preload, with a fake eas-cli ---------------------------------------------------------------------

function fakeEasCli(dir, version) {
  const w = (rel, s) => { fs.mkdirSync(path.dirname(path.join(dir, rel)), { recursive: true }); fs.writeFileSync(path.join(dir, rel), s); };
  w('package.json', JSON.stringify({ name: 'eas-cli', version }));
  w('build/build/utils/repository.js', "exports.makeProjectTarballAsync = async () => ({ size: 1, path: 'ORIGINAL' });\n");
  w('build/utils/expoUpdatesCli.js', "exports.expoUpdatesCommandAsync = async (dir, args) => 'ORIGINAL ' + args[0];\n");
  w('build/build/local.js', 'exports.runLocalBuildAsync = async () => "ran";\n');
  w('build/vcs/clients/git.js', 'class GitClient { constructor(o) { this.requireCommit = o.requireCommit; this.cwd = o.cwd; }\n  async isCommitRequiredAsync() { return false; }\n  async getRootPathAsync() { return this.cwd; } }\nexports.default = GitClient;\n');
  w('build/vcs/clients/noVcs.js', 'class NoVcsClient {}\nexports.default = NoVcsClient;\n');
  w('build/vcs/git.js', "exports.gitStatusAsync = async () => '';\n");
  w('build/utils/paths.js', `exports.getTmpDirectory = () => ${JSON.stringify(path.join(dir, 'tmp'))};\n`);
  // fake Ignore: .git, node_modules and *.log only
  w('build/vcs/local.js', "exports.EASIGNORE_FILENAME = '.easignore';\nexports.Ignore = { createForCopyingAsync: async () => ({ ignores: r => /(^|\\/)(\\.git|node_modules)$/.test(r) || r.endsWith('.log') }),\n  createForCheckingAsync: async () => ({ ignores: () => false }) };\n");
  return dir;
}

function testPreload() {
  const fx = make({ dir: path.join(T, 'fx-preload'), manager: 'npm', scale: 2, blobs: 0 });
  const preload = path.join(EAS, 'wsm-eas-preload.cjs');
  const runIn = (eas, code, env = {}) => spawnSync(process.execPath, ['-e', code], {
    encoding: 'utf8', env: { ...process.env, WSM_EAS_QUIET: '0', NODE_OPTIONS: `--require=${preload} --max-old-space-size=4096`, ...env },
  });
  const good = fakeEasCli(path.join(T, 'fake', 'node_modules', 'eas-cli'), '28.3.1');
  const code = `
    const repo = require(${JSON.stringify(path.join(good, 'build/build/utils/repository.js'))});
    const Git = require(${JSON.stringify(path.join(good, 'build/vcs/clients/git.js'))}).default;
    const cli = require(${JSON.stringify(path.join(good, 'build/utils/expoUpdatesCli.js'))});
    (async () => {
      const r = await repo.makeProjectTarballAsync(new Git({ requireCommit: false, cwd: ${JSON.stringify(fx)} }));
      const o = await repo.makeProjectTarballAsync(new Git({ requireCommit: true, cwd: ${JSON.stringify(fx)} }));
      const u = await cli.expoUpdatesCommandAsync('/nonexistent', ['fingerprint:generate']);
      console.log(JSON.stringify({ r, o, u, nodeOptions: process.env.NODE_OPTIONS || '' }));
    })();`;
  const p = runIn(good, code, { WSM_EAS_ARCHIVE_CACHE: '1', WSM_EAS_RV_CACHE: '1' });
  let res = null;
  try { res = JSON.parse(p.stdout.trim().split('\n').pop()); } catch { /* reported below */ }
  check(res && res.r.path !== 'ORIGINAL' && fs.existsSync(res.r.path) && res.r.size > 0, 'preload: makeProjectTarballAsync served by the cache', p.stderr);
  check(res && res.o.path === 'ORIGINAL' && /requireCommit is true/.test(p.stderr), 'preload: requireCommit falls back to eas-cli\'s own code, with the reason logged');
  check(res && res.u === 'ORIGINAL fingerprint:generate', 'preload: other expo-updates commands untouched');
  check(res && res.nodeOptions === '--max-old-space-size=4096', 'preload removes itself from NODE_OPTIONS for child processes', res && res.nodeOptions);
  check(/Compressed project files .* \[wsm-eas cache\]/.test(p.stderr), 'preload prints a "Compressed project files" line for log readers');
  if (res) {
    const x = extract(res.r.path, path.join(T, 'x-preload'));
    check(fs.existsSync(path.join(x, 'apps/mobile/app.json')) && !fs.existsSync(path.join(x, 'debug.log')) && gitFacts(x), 'preload archive: working tree + .git');
  }
  // the payload path has a space in the guest (~/Library/Application Support): load it from one
  const spaced = path.join(T, 'Application Support', 'eas');
  fs.cpSync(EAS, spaced, { recursive: true });
  const envOut = spawnSync(process.execPath, [path.join(spaced, 'wsm-eas.cjs'), 'env'], { encoding: 'utf8', env: { ...process.env, NODE_OPTIONS: '--max-old-space-size=4096' } }).stdout;
  const nodeOpts = (envOut.match(/^NODE_OPTIONS=(.*)$/m) || [])[1];
  // (node runs wsm-eas.cjs from its real path: on macOS /var/folders/... is /private/var/folders/...)
  check(nodeOpts === `--max-old-space-size=4096 --require="${path.join(fs.realpathSync(spaced), 'wsm-eas-preload.cjs')}"`, 'env: preload path quoted, other options kept', nodeOpts);
  const sp = spawnSync(process.execPath, ['-e', code], { encoding: 'utf8', env: { ...process.env, WSM_EAS_QUIET: '0', NODE_OPTIONS: nodeOpts, WSM_EAS_ARCHIVE_CACHE: '1' } });
  check(sp.status === 0 && /\[wsm-eas\] archive/.test(sp.stderr) && /"nodeOptions":"--max-old-space-size=4096"/.test(sp.stdout), 'preload from a path with a space: loads, hooks, removes itself', sp.stderr + sp.stdout);
  // (in a child: loading the preload here would hook this test process)
  const ws = spawnSync(process.execPath, ['-e', `const { withoutSelf: w } = require(${JSON.stringify(path.join(EAS, 'wsm-eas-preload.cjs'))});
    console.log(JSON.stringify([w('-r /a/wsm-eas-preload.cjs --x'), w('--require "/a b/wsm-eas-preload.cjs"'), w('--require=/x/other.cjs')]));`], { encoding: 'utf8' });
  check(ws.stdout.trim() === JSON.stringify(['--x', '', '--require=/x/other.cjs']), 'self-removal: -r, quoted, and leaves other --require alone', ws.stdout + ws.stderr);
  const twice = spawnSync(process.execPath, [path.join(spaced, 'wsm-eas.cjs'), 'env'], { encoding: 'utf8', env: { ...process.env, NODE_OPTIONS: nodeOpts } }).stdout;
  check((twice.match(/wsm-eas-preload/g) || []).length === 1, 'env run twice does not add the preload twice');
  const off = runIn(good, code, {});
  check(/"path":"ORIGINAL"/.test(off.stdout), 'preload with the caches off changes nothing');
  const old = fakeEasCli(path.join(T, 'fake-old', 'node_modules', 'eas-cli'), '9.0.0');
  const p2 = runIn(old, code.split(JSON.stringify(good)).join(JSON.stringify(old)).replace(/fake\/node_modules/g, 'fake-old/node_modules'), { WSM_EAS_ARCHIVE_CACHE: '1' });
  check(/"path":"ORIGINAL"/.test(p2.stdout) && /not a version these caches were checked against/.test(p2.stderr), 'unknown eas-cli major: left alone, says so');
  const overlapCode = `
    const repo = require(${JSON.stringify(path.join(good, 'build/build/utils/repository.js'))});
    const local = require(${JSON.stringify(path.join(good, 'build/build/local.js'))});
    const Git = require(${JSON.stringify(path.join(good, 'build/vcs/clients/git.js'))}).default;
    (async () => {
      const r = await repo.makeProjectTarballAsync(new Git({ requireCommit: false, cwd: ${JSON.stringify(fx)} }));
      await local.runLocalBuildAsync();
      console.log(JSON.stringify({ size: r.size, existedAfter: require('fs').existsSync(r.path) }));
    })();`;
  const ov = (...argv) => {
    const q = spawnSync(process.execPath, ['-e', overlapCode, '--', ...argv], { encoding: 'utf8',
      env: { ...process.env, NODE_OPTIONS: `--require=${preload}`, WSM_EAS_ARCHIVE_CACHE: '1', WSM_EAS_ARCHIVE_OVERLAP: '1', WSM_EAS_QUIET: '0' } });
    try { return { ...JSON.parse(q.stdout.trim()), err: q.stderr }; } catch { return { err: q.stderr + q.stdout }; }
  };
  const o1 = ov();
  check(o1.size > 0 && o1.existedAfter, 'overlap is off without --local (archive returned complete)', o1.err);
  const o2 = ov('--local');
  check(o2.size === 0 && o2.existedAfter && /continues in the background/.test(o2.err), 'with --local the archive is returned at once and awaited before the build plugin runs', o2.err);
}

// ---- with the real eas-cli -------------------------------------------------------------------------------

async function testAgainstEasCli() {
  const { reference } = require('./eas-reference.cjs');
  const fx = make({ dir: path.join(T, 'fx-eq'), manager: 'pnpm', scale: 20, blobs: 2, blobKb: 16 });
  for (const mode of ['git', 'novcs']) {
    const ref = await reference(EAS_CLI, fx, mode);
    const out = path.join(T, `eq-${mode}.tar.gz`);
    const ignored = await A.easIgnoreMatcher(EAS_CLI, fx);
    await A.buildArchive({ root: fx, outFile: out, cacheDir: C.projectCacheDir(fx), ignored, includeGit: mode === 'git', easignorePath: path.join(fx, '.easignore'), level: 1 });
    const a = extract(ref.path, path.join(T, `eq-ref-${mode}`));
    const b = extract(out, path.join(T, `eq-ours-${mode}`));
    const d = diffTrees(tree(a), tree(b));
    check(d.length === 0, `${mode}: same working-tree files, modes, links and contents as eas-cli's archive`, d.slice(0, 20));
    const fa = gitFacts(a); const fb = gitFacts(b);
    check(JSON.stringify(fa) === JSON.stringify(fb), `${mode}: same .git (HEAD, tree, ref, shallow, origin, fsck)`, { fa, fb });
    if (mode === 'git') {
      const ga = [...tree(path.join(a, '.git'), { skipGit: false }).keys()].filter(k => !/^logs|^index$|^FETCH_HEAD|^objects\/pack\//.test(k)).sort();
      const gb = [...tree(path.join(b, '.git'), { skipGit: false }).keys()].filter(k => !/^logs|^index$|^FETCH_HEAD|^objects\/pack\//.test(k)).sort();
      check(JSON.stringify(ga) === JSON.stringify(gb), 'git: same .git file list', diffTrees(new Map(ga.map(k => [k, 1])), new Map(gb.map(k => [k, 1]))));
    }
    fs.rmSync(ref.path, { force: true });
  }

  // generated .easignore: plan checked with eas-cli's matcher, then eas-cli's own archive with it
  const r = E.generate({ root: fx, appDir: 'apps/mobile' });
  const v = E.verify(r, EAS_CLI);
  check(v.problems.length === 0, 'easignore plan passes the eas-cli matcher checks', v.problems);
  check(v.after < v.before && v.byRule.get('package: apps/web') > 0 && v.byRule.get('doc: docs') > 0, 'the plan drops files, each explained by a rule', Object.fromEntries(v.byRule));
  const before = await reference(EAS_CLI, fx, 'git');
  const tb = tree(extract(before.path, path.join(T, 'ei-before')));
  fs.writeFileSync(path.join(fx, '.easignore'), r.text);
  const after = await reference(EAS_CLI, fx, 'git');
  const ta = tree(extract(after.path, path.join(T, 'ei-after')));
  const added = [...ta.keys()].filter(k => !tb.has(k) && k !== '.easignore');
  const removed = [...tb.keys()].filter(k => !ta.has(k));
  check(added.length === 0, 'with the .easignore eas-cli packs nothing it did not pack before', added);
  check(removed.length > 0 && removed.every(k => /^(apps\/web\/(?!package\.json)|docs|design|media|packages\/web-only\/(?!package\.json))/.test(k)), 'it drops only the excluded packages\' contents and doc/media dirs', removed.filter(k => !/^(apps\/web\/|docs|design|media|packages\/web-only\/)/.test(k)));
  check(ta.has('apps/web/package.json') && ta.has('packages/web-only/package.json') && ta.has('apps/admin/scripts/setup.js') && ta.has('packages/cli/bin/acme.js'), 'excluded packages keep package.json; kept-whole packages are whole');
  check(!ta.has('apps/mobile/release.keystore') && ta.has('apps/mobile/debug.keystore') && !ta.has('debug.log'), '.gitignore rules still apply through the .easignore');
  check(fs.existsSync(path.join(T, 'ei-after', '.git', 'HEAD')), '.git still packed (no --exclude-git)');
  const ours = path.join(T, 'ei-ours.tar.gz');
  await A.buildArchive({ root: fx, outFile: ours, cacheDir: C.projectCacheDir(fx), ignored: await A.easIgnoreMatcher(EAS_CLI, fx), includeGit: true, easignorePath: path.join(fx, '.easignore'), level: 1 });
  const d2 = diffTrees(ta, tree(extract(ours, path.join(T, 'ei-ours'))));
  check(d2.length === 0, 'with the .easignore the cached archive still equals eas-cli\'s', d2.slice(0, 10));
  fs.writeFileSync(path.join(fx, '.easignore'), E.generate({ root: fx, appDir: 'apps/mobile', excludeGit: true }).text);
  const noGit = await reference(EAS_CLI, fx, 'git');
  check(!fs.existsSync(path.join(extract(noGit.path, path.join(T, 'ei-nogit')), '.git')), '--exclude-git: eas-cli leaves .git out');
  fs.rmSync(path.join(fx, '.easignore'));

  // the preload inside the real eas-cli
  const preload = path.join(EAS, 'wsm-eas-preload.cjs');
  const p = spawnSync(process.execPath, [path.join(__dirname, 'eas-reference.cjs'), EAS_CLI, fx, 'git'], {
    encoding: 'utf8', env: { ...process.env, WSM_EAS_QUIET: '0', NODE_OPTIONS: `--require=${preload}`, WSM_EAS_ARCHIVE_CACHE: '1' },
  });
  check(p.status === 0 && /\[wsm-eas\] archive (reused|assembled)/.test(p.stderr), 'preload hooks the real eas-cli', p.stderr + p.stdout);
  if (p.status === 0) {
    const r2 = JSON.parse(p.stdout.trim());
    const ref = await reference(EAS_CLI, fx, 'git');
    const d3 = diffTrees(tree(extract(ref.path, path.join(T, 'pl-ref'))), tree(extract(r2.path, path.join(T, 'pl-ours'))));
    check(d3.length === 0, 'real eas-cli + preload: same archive contents as without', d3.slice(0, 10));
  }
}

(async () => {
  await testTar();
  await testArchiveCache();
  await testRuntime();
  testEasignore();
  testTimings();
  testPreload();
  if (EAS_CLI) await testAgainstEasCli();
  else console.log('# EAS_CLI_DIR not set: equivalence with eas-cli skipped');
  console.log(`# ${count - fails}/${count} passed`);
  process.exit(fails ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
