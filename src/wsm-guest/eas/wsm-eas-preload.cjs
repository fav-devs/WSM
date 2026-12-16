'use strict';
// Preload for eas-cli: plugs the archive and runtime-version caches into an unmodified eas-cli
// (docs/eas-prestage.md). MacBuild runs eas with
//     NODE_OPTIONS="--require <payload>/src/wsm-guest/eas/wsm-eas-preload.cjs"
//     WSM_EAS_ARCHIVE_CACHE=1 WSM_EAS_RV_CACHE=1
// Nothing here edits eas-cli's files. When a module is loaded whose path ends in one of the eas-cli
// files below, one export is wrapped; the wrapper falls back to eas-cli's own code on any error.
//   build/build/utils/repository.js     makeProjectTarballAsync  (WSM_EAS_ARCHIVE_CACHE)
//   build/utils/expoUpdatesCli.js       expoUpdatesCommandAsync  (WSM_EAS_RV_CACHE, runtimeversion:resolve only)
//   build/build/local.js                runLocalBuildAsync       (waits for an overlapped archive)
// The preload removes itself from NODE_OPTIONS, so the build plugin and the tools it starts do not load it.

const Module = require('module');
const path = require('path');
const fs = require('fs');
const crypto = require('crypto');

const SELF = __filename;
const TESTED_EAS_CLI = /^28\./;   // the eas-cli major whose internals this was checked against (28.3.1)

// Matches `--require=PATH`, `--require PATH`, `-r PATH`, with PATH bare or in double quotes (Node's
// NODE_OPTIONS quoting; the payload path has a space: ~/Library/Application Support/...).
const SELF_OPTION = /(?:--require|-r)(?:=|\s+)(?:"[^"]*wsm-eas-preload\.cjs"|[^\s"]*wsm-eas-preload\.cjs)/g;
function withoutSelf(v) { return (v || '').replace(SELF_OPTION, '').replace(/\s+/g, ' ').trim(); }
(function stripSelfFromNodeOptions() {
  const cleaned = withoutSelf(process.env.NODE_OPTIONS);
  if (cleaned) process.env.NODE_OPTIONS = cleaned; else delete process.env.NODE_OPTIONS;
})();

let common;
const lib = () => (common ||= require('./lib/common.cjs'));
const wrapped = new WeakSet();
let pendingArchive = null;
let easCliDir = null;
let warnedVersion = false;

function cacheMode(name) {
  const v = (process.env[name] || '').toLowerCase();
  if (!v || /^(0|false|no|off)$/.test(v)) return 'off';
  return v === 'verify' ? 'verify' : 'on';
}

function versionOk(dir) {
  try {
    const v = JSON.parse(fs.readFileSync(path.join(dir, 'package.json'), 'utf8')).version;
    if (TESTED_EAS_CLI.test(v) || process.env.WSM_EAS_ANY_VERSION === '1') return true;
    if (!warnedVersion) lib().log(`eas-cli ${v} is not a version these caches were checked against; leaving eas-cli alone (WSM_EAS_ANY_VERSION=1 overrides)`);
    warnedVersion = true;
    return false;
  } catch { return false; }
}

const TARGETS = [
  { suffix: path.join('eas-cli', 'build', 'build', 'utils', 'repository.js'), patch: patchRepository },
  { suffix: path.join('eas-cli', 'build', 'utils', 'expoUpdatesCli.js'), patch: patchExpoUpdatesCli },
  { suffix: path.join('eas-cli', 'build', 'build', 'local.js'), patch: patchLocal },
];
const REQUEST_HINT = /(repository|expoUpdatesCli|local)(\.js)?$/;

const origLoad = Module._load;
Module._load = function (request, parent, isMain) {
  const exp = origLoad.apply(this, arguments);
  if (typeof request !== 'string' || !REQUEST_HINT.test(request) || !exp || wrapped.has(exp)) return exp;
  let file;
  try { file = Module._resolveFilename(request, parent, isMain); } catch { return exp; }
  for (const t of TARGETS) {
    if (!file.endsWith(t.suffix)) continue;
    wrapped.add(exp);
    const dir = file.slice(0, file.length - t.suffix.length) + 'eas-cli';
    if (!versionOk(dir)) break;
    easCliDir = dir;
    try { t.patch(exp, dir); } catch (e) { lib().log(`could not hook ${t.suffix}: ${e.message}`); }
    break;
  }
  return exp;
};

// ---- archive ---------------------------------------------------------------------------------------

function patchRepository(repo, dir) {
  const original = repo.makeProjectTarballAsync;
  if (typeof original !== 'function') throw new Error('makeProjectTarballAsync not found');
  const mode = cacheMode('WSM_EAS_ARCHIVE_CACHE');
  if (mode === 'off') return;
  repo.makeProjectTarballAsync = async function wsmMakeProjectTarballAsync(vcsClient) {
    const overlap = lib().envFlag('WSM_EAS_ARCHIVE_OVERLAP') && process.argv.includes('--local');
    const job = cachedTarball(vcsClient, dir, mode).catch(async e => {
      lib().log(`archive cache not used (${e.message}); eas-cli builds the archive itself`);
      lib().recordTiming({ kind: 'archive', fallback: e.message });
      return original.call(this, vcsClient);
    });
    if (!overlap) return job;
    // The local build plugin is the first reader of the file; runLocalBuildAsync waits for it.
    const outFile = path.join(easTmpDir(dir), `${crypto.randomUUID()}.tar.gz`);
    pendingArchive = job.then(r => { if (r.path !== outFile) fs.renameSync(r.path, outFile); return r; });
    pendingArchive.catch(() => {});
    lib().log('archive continues in the background while eas-cli resolves the runtime version and the job');
    return { size: 0, path: outFile };
  };
}

function patchLocal(local) {
  const original = local.runLocalBuildAsync;
  if (typeof original !== 'function') return;
  local.runLocalBuildAsync = async function (...args) {
    if (pendingArchive) {
      const t = Date.now();
      await pendingArchive;
      const waited = Date.now() - t;
      if (waited > 50) lib().log(`waited ${lib().fmtMs(waited)} for the overlapped archive`);
      pendingArchive = null;
    }
    return original.apply(this, args);
  };
}

function easTmpDir(dir) {
  // eas-cli's getTmpDirectory(), from its own module so the path matches.
  return require(path.join(dir, 'build', 'utils', 'paths.js')).getTmpDirectory();
}

async function cachedTarball(vcsClient, dir, mode) {
  const { buildArchive, summary } = require('./lib/archive.cjs');
  const c = lib();
  const GitClient = require(path.join(dir, 'build', 'vcs', 'clients', 'git.js')).default;
  const NoVcsClient = require(path.join(dir, 'build', 'vcs', 'clients', 'noVcs.js')).default;
  const { Ignore, EASIGNORE_FILENAME } = require(path.join(dir, 'build', 'vcs', 'local.js'));
  let root;
  let includeGit;
  if (vcsClient instanceof GitClient) {
    if (vcsClient.requireCommit) throw new Error('requireCommit is true in eas.json (the archive is a git checkout; not cached)');
    if (await vcsClient.isCommitRequiredAsync()) throw new Error('uncommitted changes with requireCommit');
    root = await vcsClient.getRootPathAsync();
    await assertCaseSensitivityUnchanged(dir, root);
    const easignore = path.join(root, EASIGNORE_FILENAME);
    includeGit = !(fs.existsSync(easignore) && (await Ignore.createForCheckingAsync(root)).ignores('.git'));
  } else if (vcsClient instanceof NoVcsClient) {
    root = path.normalize(await vcsClient.getRootPathAsync());
    includeGit = false;
  } else {
    throw new Error(`unknown VCS client ${vcsClient && vcsClient.constructor && vcsClient.constructor.name}`);
  }
  const ignore = await Ignore.createForCopyingAsync(root);
  const tmp = easTmpDir(dir);
  fs.mkdirSync(tmp, { recursive: true });
  const outFile = path.join(tmp, `${crypto.randomUUID()}.tar.gz`);
  const level = Number(process.env.WSM_EAS_GZIP_LEVEL || (process.argv.includes('--local') ? 1 : 6));
  const stats = await buildArchive({
    root, outFile, cacheDir: c.projectCacheDir(root), level,
    ignored: async rels => rels.map(r => ignore.ignores(r)),
    includeGit, easignorePath: path.join(root, EASIGNORE_FILENAME),
    verify: mode === 'verify',
    concurrency: Number(process.env.WSM_EAS_CONCURRENCY || 4),
  });
  c.log(summary(stats));
  // Same wording as eas-cli's spinner, so log readers find it either way.
  process.stderr.write(`✔ Compressed project files ${c.fmtMs(stats.timings.total)} (${c.fmtBytes(stats.size)}) [wsm-eas cache]\n`);
  c.recordTiming({ kind: 'archive', root, ...stats, git: stats.git });
  return { size: stats.size, path: outFile };
}

// eas-cli's check (vcs/clients/git.js) that git would not see new changes with core.ignorecase=false.
async function assertCaseSensitivityUnchanged(dir, root) {
  if (process.platform !== 'darwin') return;
  const { gitStatusAsync } = require(path.join(dir, 'build', 'vcs', 'git.js'));
  const [before, after] = await Promise.all([
    gitStatusAsync({ showUntracked: true, cwd: root, ignoreDirtySubmodules: true }),
    gitStatusAsync({ showUntracked: true, cwd: root, caseSensitive: true, ignoreDirtySubmodules: true }),
  ]);
  if (before !== after) throw new Error('filename casing differs between the file system and git (eas-cli reports the files)');
}

// ---- runtime version ---------------------------------------------------------------------------------

function patchExpoUpdatesCli(cli) {
  const original = cli.expoUpdatesCommandAsync;
  if (typeof original !== 'function') throw new Error('expoUpdatesCommandAsync not found');
  const mode = cacheMode('WSM_EAS_RV_CACHE');
  if (mode === 'off') return;
  cli.expoUpdatesCommandAsync = async function wsmExpoUpdatesCommandAsync(projectDir, args, options = {}) {
    if (!Array.isArray(args) || args[0] !== 'runtimeversion:resolve') return original.apply(this, arguments);
    const c = lib();
    const t = Date.now();
    let cliPath = null;
    try { cliPath = require.resolve('expo-updates/bin/cli', { paths: [projectDir] }); } catch { /* original reports it */ }
    if (!cliPath) return original.apply(this, arguments);
    const { cachedResolve } = require('./lib/runtime.cjs');
    let ran = false;
    try {
      const r = await cachedResolve({
        cacheDir: c.projectCacheDir(projectDir), projectDir, args, cwd: options.cwd, cliPath, mode,
        env: { ...process.env, ...(options.env || {}) },
        run: () => { ran = true; return original.call(this, projectDir, args, options); },
      });
      const ms = Date.now() - t;
      const what = r.hit ? 'cached' : r.verified !== undefined ? 'ran (verify mode)' : `ran (${r.why || 'no entry'})`;
      const v = r.verified === undefined ? '' : r.verified ? '; verify: cache agreed' : '; verify: CACHE WOULD HAVE BEEN WRONG';
      c.log(`runtimeversion:resolve ${args.slice(1).join(' ')}: ${what} in ${c.fmtMs(ms)}${v}`);
      c.recordTiming({ kind: 'runtimeversion', hit: r.hit, ms, why: r.why, verified: r.verified });
      return r.stdout;
    } catch (e) {
      if (ran) throw e;   // the command itself failed: report it as eas-cli would
      c.log(`runtimeversion cache not used (${e.message})`);
      return original.apply(this, arguments);
    }
  };
}

module.exports = { SELF, withoutSelf, get easCliDir() { return easCliDir; } };
