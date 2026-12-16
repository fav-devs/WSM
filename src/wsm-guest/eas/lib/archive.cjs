'use strict';
// Cached, incremental version of eas-cli's makeProjectTarballAsync (docs/eas-prestage.md).
//
// What eas-cli 28 puts in the project tarball when requireCommit is false (vcs/clients/git.js):
//   1. `.git` of `git clone --no-checkout --no-hardlinks --depth 1 file://<git top level>`
//      (left out when .easignore ignores `.git`);
//   2. every working-tree path that `fs.cp(root, clone, { filter })` copies, where filter is
//      eas-cli's Ignore (.git and node_modules always; .easignore if it exists, else every .gitignore).
// With EAS_NO_VCS=1 (NoVcsClient) only part 2.
//
// Here:
//   - part 1 depends only on HEAD, the HEAD ref, the root path and the git version/config, so it is
//     cloned once per HEAD and kept as a ready gzip member;
//   - part 2 is walked with the same filter and cut into chunks at path-hash boundaries; each chunk is
//     a gzip member cached under the hash of its entries' lstat data (size, mtime, ctime, inode, mode,
//     link target). A changed file rebuilds only its chunk;
//   - the archive is the members concatenated. If no member changed, the previous archive is reused.
// Chunk files are named by key and written by rename, so two builds of one repository can share them.

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const { sha256, git, run, pool, writeFileAtomic, readJson, fmtMs, fmtBytes } = require('./common.cjs');
const tar = require('./tar.cjs');

const FORMAT = 'wsm-eas-archive-v1';
const CHUNK_CUT_MOD = 64;            // average entries per chunk
const CHUNK_MAX_BYTES = 16 << 20;    // also cut when a chunk holds this much
const BIG_FILE = 8 << 20;            // files this large get a chunk of their own
const RACY_NS = BigInt(Number(process.env.WSM_EAS_RACY_MS ?? 2000)) * 1000000n;   // files changed this close to the scan are not cached
const KEEP_ARCHIVES = 3;
const STORED_EXT = new Set(['pack', 'png', 'jpg', 'jpeg', 'gif', 'webp', 'heic', 'mp4', 'mov', 'm4v', 'mp3', 'm4a',
  'aac', 'zip', 'gz', 'tgz', 'xz', 'bz2', '7z', 'jar', 'aar', 'apk', 'aab', 'ipa', 'woff2', 'br', 'zst']);

function fnv1a(s) {
  let h = 0x811c9dc5;
  for (let i = 0; i < s.length; i++) { h ^= s.charCodeAt(i); h = Math.imul(h, 0x01000193) >>> 0; }
  return h;
}

// Walks `root` the way fs.cp(root, dst, { recursive: true, verbatimSymlinks: true, filter }) does:
// each path relative to root goes through `ignored` (true = skip); a skipped directory is not entered;
// symbolic links are kept as links. ignored(rels) takes and returns arrays (one call per directory).
async function walk(root, ignored, { prefix = '' } = {}) {
  const out = [];
  async function visit(abs, rel) {
    const names = await fs.promises.readdir(abs);
    names.sort();
    const rels = names.map(n => (rel ? `${rel}/${n}` : n));
    const skip = await ignored(rels);
    const subdirs = [];
    await Promise.all(names.map(async (n, i) => {
      if (skip[i]) return;
      const a = path.join(abs, n);
      const st = await fs.promises.lstat(a, { bigint: true });
      const e = {
        rel: prefix + rels[i], abs: a, mode: Number(st.mode & 0o7777n), size: 0,
        mtimeNs: st.mtimeNs, ctimeNs: st.ctimeNs, ino: st.ino, linkname: '',
      };
      if (st.isDirectory()) { e.type = 'dir'; subdirs.push([a, rels[i]]); }
      else if (st.isFile()) { e.type = 'file'; e.size = Number(st.size); }
      else if (st.isSymbolicLink()) { e.type = 'symlink'; e.linkname = await fs.promises.readlink(a); }
      else {
        const err = new Error(`cannot archive ${a}: not a file, directory or symbolic link`);
        err.code = 'WSM_UNSUPPORTED';
        throw err;
      }
      out.push(e);
    }));
    await Promise.all(subdirs.map(([a, r]) => visit(a, r)));
  }
  await visit(root, '');
  out.sort((x, y) => (x.rel < y.rel ? -1 : x.rel > y.rel ? 1 : 0));
  return out;
}

function storedOnly(e) {
  if (e.type !== 'file') return false;
  const dot = e.rel.lastIndexOf('.');
  return dot > 0 && STORED_EXT.has(e.rel.slice(dot + 1).toLowerCase());
}

// Cuts sorted entries into chunks. A cut falls after an entry whose path hash says so, so inserting or
// removing a file moves at most the boundaries next to it.
function planChunks(entries) {
  const chunks = [];
  let cur = [];
  let bytes = 0;
  const flush = () => { if (cur.length) chunks.push(cur); cur = []; bytes = 0; };
  for (const e of entries) {
    if (e.type === 'file' && e.size >= BIG_FILE) { flush(); cur.push(e); flush(); continue; }
    cur.push(e);
    bytes += e.size;
    if (fnv1a(e.rel) % CHUNK_CUT_MOD === 0 || bytes >= CHUNK_MAX_BYTES) flush();
  }
  flush();
  return chunks;
}

async function contentHash(e) {
  if (e.type !== 'file') return '';
  return crypto.createHash('sha256').update(await fs.promises.readFile(e.abs)).digest('hex');
}

async function chunkKey(entries, level, verify) {
  const h = crypto.createHash('sha256').update(`${FORMAT}\0${level}\0`);
  for (const e of entries) {
    h.update(`${e.rel}\0${e.type}\0${e.mode}\0${e.size}\0${e.linkname}\0`);
    if (verify) h.update(await contentHash(e));
    else h.update(`${e.mtimeNs}\0${e.ctimeNs}\0${e.ino}\0`);
    h.update('\n');
  }
  return h.digest('hex');
}

function tarEntries(entries) {
  return entries.map(e => ({
    name: `project/${e.rel}`, type: e.type, mode: e.type === 'dir' ? e.mode | 0o200 : e.mode,
    size: e.size, mtime: Number(e.mtimeNs / 1000000000n), linkname: e.linkname, src: e.abs,
  }));
}

function chunkLevel(entries, level) {
  const total = entries.reduce((n, e) => n + e.size, 0);
  const stored = entries.reduce((n, e) => n + (storedOnly(e) ? e.size : 0), 0);
  return total >= 1 << 20 && stored / total > 0.9 ? 0 : level;
}

function tmpName(dir, base) { return path.join(dir, `${base}.${process.pid}.${crypto.randomBytes(4).toString('hex')}.tmp`); }

async function concatFiles(out, files) {
  const ws = fs.createWriteStream(out);
  const done = new Promise((res, rej) => ws.on('finish', res).on('error', rej));
  for (const f of files) {
    if (Buffer.isBuffer(f)) { if (!ws.write(f)) await new Promise(r => ws.once('drain', r)); continue; }
    for await (const d of fs.createReadStream(f, { highWaterMark: 1 << 20 })) {
      if (!ws.write(d)) await new Promise(r => ws.once('drain', r));
    }
  }
  ws.end();
  await done;
}

function linkOrCopy(src, dst) {
  try { fs.rmSync(dst, { force: true }); fs.linkSync(src, dst); return 'link'; } catch { /* other volume */ }
  fs.copyFileSync(src, dst, fs.constants.COPYFILE_FICLONE);
  return 'copy';
}

// ---- part 1: the shallow clone's .git -----------------------------------------------------------

// The URL eas-cli clones from (GitClient.makeShallowCopyAsync): `git rev-parse --show-toplevel`, which is the real
// path (macOS: /var/... is /private/var/...; any symlinked project dir), as file://<top> or, on Windows, file:///<C:/top>.
// It ends up as remote.origin.url in the archive's .git, so it must be this one and not the root as we were given it.
function cloneUrl(top) {
  return process.platform === 'win32' ? `file:///${top}` : `file://${top}`;
}

async function gitPartKey(root) {
  const [top, head, ref, ver, cfg] = await Promise.all([
    git(root, ['rev-parse', '--show-toplevel']),
    git(root, ['rev-parse', 'HEAD']),
    git(root, ['symbolic-ref', '-q', 'HEAD'], { allowFail: true }),
    git(root, ['--version']),
    // every config scope: clone behaviour (templates, pack settings, replace refs) can come from any of them
    git(root, ['config', '--list', '--show-scope'], { allowFail: true }),
  ]);
  const url = cloneUrl(top.trim());
  return { head: head.trim(), url, key: sha256('git-part-v2', path.resolve(root), url, head.trim(), ref.trim(), ver.trim(), cfg) };
}

// Same commands as GitClient.makeShallowCopyAsync for the clone (requireCommit false), then the
// clone's .git as gzip members: pack files stored, the rest at `level`.
async function buildGitPart(root, url, cacheDir, key, level, easignorePath) {
  const work = fs.mkdtempSync(path.join(cacheDir, 'clone-'));
  const dest = path.join(work, 'c');
  try {
    await run('git', ['clone', '--no-checkout', '--no-hardlinks', '--depth', '1', url, dest], { cwd: root });
    if (easignorePath && fs.existsSync(easignorePath)) {
      const list = (await git(dest, ['ls-files', '--exclude-from', easignorePath, '--ignored', '--cached', '-z'])).split('\0').filter(Boolean);
      for (const f of list) fs.rmSync(path.join(dest, f), { recursive: true, force: true });
    }
    const entries = [];
    const st = await fs.promises.lstat(path.join(dest, '.git'), { bigint: true });
    entries.push({ rel: '.git', abs: path.join(dest, '.git'), type: 'dir', mode: Number(st.mode & 0o7777n), size: 0, mtimeNs: st.mtimeNs, linkname: '' });
    entries.push(...await walk(path.join(dest, '.git'), async rels => rels.map(() => false), { prefix: '.git/' }));
    const packs = entries.filter(storedOnly);
    const rest = entries.filter(e => !storedOnly(e));
    const parts = [];
    if (rest.length) { const f = tmpName(work, 'rest'); await tar.writeChunk(f, tarEntries(rest), level); parts.push(f); }
    if (packs.length) { const f = tmpName(work, 'pack'); await tar.writeChunk(f, tarEntries(packs), 0); parts.push(f); }
    const out = path.join(cacheDir, 'git', `${key}.gz`);
    fs.mkdirSync(path.dirname(out), { recursive: true });
    const tmp = tmpName(path.dirname(out), key);
    await concatFiles(tmp, parts);
    fs.renameSync(tmp, out);
    return { file: out, files: entries.length, bytes: entries.reduce((n, e) => n + e.size, 0) };
  } finally {
    fs.rmSync(work, { recursive: true, force: true });
  }
}

// ---- the archive ----------------------------------------------------------------------------------

// opts:
//   root          project root (git top level, as eas-cli resolves it)
//   outFile       where the .tar.gz goes (eas-cli's tmp dir; the build plugin deletes it afterwards)
//   cacheDir      per-project cache directory
//   ignored       async (rels[]) => bool[]; eas-cli's Ignore.createForCopyingAsync(root).ignores
//   includeGit    false for EAS_NO_VCS=1, or when .easignore ignores `.git`
//   easignorePath for the clone step, as eas-cli does it
//   level         gzip level for compressible chunks (default 1)
//   verify        key chunks on file contents instead of lstat data (slower, for checking the cache)
//   concurrency   chunks built at once
async function buildArchive(opts) {
  const t0 = Date.now();
  const { root, outFile, cacheDir, ignored } = opts;
  const level = opts.level ?? 1;
  const stats = { chunks: 0, chunksBuilt: 0, chunksReused: 0, racy: 0, files: 0, bytes: 0, timings: {} };
  // the cache holds the same bytes as the archive (untracked .env files included): owner only
  fs.mkdirSync(cacheDir, { recursive: true, mode: 0o700 });
  try { fs.chmodSync(cacheDir, 0o700); } catch { /* not ours to change */ }
  fs.mkdirSync(path.join(cacheDir, 'chunks'), { recursive: true });
  const runTmp = fs.mkdtempSync(path.join(cacheDir, 'run-'));
  try {
    // part 1 runs while part 2 is walked
    const gitPromise = opts.includeGit ? (async () => {
      const t = Date.now();
      const { key, head, url } = await gitPartKey(root);
      const file = path.join(cacheDir, 'git', `${key}.gz`);
      let hit = fs.existsSync(file);
      if (!hit) await buildGitPart(root, url, cacheDir, key, level, opts.easignorePath);
      stats.timings.git = Date.now() - t;
      stats.git = { hit, head };
      return { key, file };
    })() : Promise.resolve(null);
    gitPromise.catch(() => {});   // awaited below; avoids an unhandled rejection while walking

    const scanStart = BigInt(Date.now()) * 1000000n;
    let t = Date.now();
    const entries = await walk(root, ignored);
    stats.timings.scan = Date.now() - t;
    stats.files = entries.filter(e => e.type === 'file').length;
    stats.bytes = entries.reduce((n, e) => n + e.size, 0);

    t = Date.now();
    const plan = planChunks(entries);
    stats.chunks = plan.length;
    const parts = await pool(plan, opts.concurrency || 4, async ents => {
      const lvl = chunkLevel(ents, level);
      const key = await chunkKey(ents, lvl, opts.verify);
      const racy = !opts.verify && ents.some(e => e.mtimeNs > scanStart - RACY_NS || e.ctimeNs > scanStart - RACY_NS);
      const cached = path.join(cacheDir, 'chunks', `${key}.gz`);
      if (!racy && fs.existsSync(cached)) { stats.chunksReused++; return { key, file: cached }; }
      const tmp = tmpName(racy ? runTmp : path.join(cacheDir, 'chunks'), key);
      await tar.writeChunk(tmp, tarEntries(ents), lvl);
      stats.chunksBuilt++;
      if (racy) { stats.racy++; return { key: `racy-${key}-${crypto.randomBytes(4).toString('hex')}`, file: tmp }; }
      fs.renameSync(tmp, cached);
      return { key, file: cached };
    });
    stats.timings.chunks = Date.now() - t;

    const gitPart = await gitPromise;
    t = Date.now();
    const rootMember = path.join(runTmp, 'root.gz');
    const rootSt = fs.statSync(root);
    await tar.writeChunk(rootMember, [{ name: 'project', type: 'dir', mode: (rootSt.mode & 0o7777) | 0o200, mtime: Math.floor(rootSt.mtimeMs / 1000) }], 9);
    const memberKeys = [...(gitPart ? [gitPart.key] : []), ...parts.map(p => p.key)];
    const archiveKey = sha256(FORMAT, memberKeys.join('\n'));
    const histFile = path.join(cacheDir, 'history.json');
    const history = readJson(histFile, []);
    const last = path.join(cacheDir, 'last.tar.gz');
    let reused = false;
    if (history[0] && history[0].archiveKey === archiveKey && !parts.some(p => p.key.startsWith('racy-'))) {
      try {
        const st = fs.statSync(last);
        if (st.size === history[0].size && st.ino === history[0].ino) {
          linkOrCopy(last, outFile);
          const st2 = fs.statSync(outFile);
          reused = st2.size === history[0].size;
        }
      } catch { reused = false; }
    }
    if (!reused) {
      const tmp = tmpName(cacheDir, 'last.tar.gz');
      await concatFiles(tmp, [rootMember, ...(gitPart ? [gitPart.file] : []), ...parts.map(p => p.file), tar.endMember()]);
      linkOrCopy(tmp, outFile);
      fs.renameSync(tmp, last);
      const st = fs.statSync(last);
      const keep = [{ archiveKey, members: memberKeys, size: st.size, ino: st.ino, at: new Date().toISOString() },
        ...history.filter(h => h.archiveKey !== archiveKey)].slice(0, KEEP_ARCHIVES);
      writeFileAtomic(histFile, JSON.stringify(keep, null, 1));
      gc(cacheDir, keep);
    }
    stats.timings.assemble = Date.now() - t;
    stats.archive = reused ? 'reused' : 'assembled';
    stats.size = fs.statSync(outFile).size;
    stats.timings.total = Date.now() - t0;
    return stats;
  } finally {
    fs.rmSync(runTmp, { recursive: true, force: true });
  }
}

// Removes chunks and git parts that none of the kept archives use, and stale temp/clone directories.
// Members written in the last 15 minutes stay: another build of the same repository (iOS and Android
// at once) may be about to use them.
function gc(cacheDir, keep) {
  const used = new Set(keep.flatMap(h => h.members));
  const recent = Date.now() - 15 * 60 * 1000;
  for (const sub of ['chunks', 'git']) {
    let names = [];
    try { names = fs.readdirSync(path.join(cacheDir, sub)); } catch { continue; }
    for (const n of names) {
      if (!n.endsWith('.gz') || used.has(n.slice(0, -3))) continue;
      const p = path.join(cacheDir, sub, n);
      try { if (fs.statSync(p).mtimeMs < recent) fs.rmSync(p, { force: true }); } catch { /* gone */ }
    }
  }
  const dayAgo = Date.now() - 24 * 3600 * 1000;
  for (const n of fs.readdirSync(cacheDir)) {
    if (!/^(run|clone)-/.test(n) && !n.endsWith('.tmp')) continue;
    try { if (fs.statSync(path.join(cacheDir, n)).mtimeMs < dayAgo) fs.rmSync(path.join(cacheDir, n), { recursive: true, force: true }); } catch { /* gone */ }
  }
}

function summary(stats) {
  const g = stats.git ? `, .git ${stats.git.hit ? 'cached' : 'cloned'} (${fmtMs(stats.timings.git)})` : ', no .git';
  return `archive ${stats.archive}: ${stats.chunksReused}/${stats.chunks} chunks reused, ${stats.chunksBuilt} built` +
    `${stats.racy ? ` (${stats.racy} just-changed, not cached)` : ''}${g}; ${stats.files} files, ${fmtBytes(stats.bytes)} -> ${fmtBytes(stats.size)}; ` +
    `scan ${fmtMs(stats.timings.scan)}, chunks ${fmtMs(stats.timings.chunks)}, assemble ${fmtMs(stats.timings.assemble)}, total ${fmtMs(stats.timings.total)}`;
}

// ---- matchers -------------------------------------------------------------------------------------

// eas-cli's own filter (vcs/local.js Ignore.createForCopyingAsync), loaded from the installed eas-cli.
async function easIgnoreMatcher(easCliDir, root) {
  const { Ignore } = require(path.join(easCliDir, 'build', 'vcs', 'local.js'));
  const ig = await Ignore.createForCopyingAsync(root);
  return async rels => rels.map(r => ig.ignores(r));
}

// Without eas-cli (tests, dry runs): git's own matcher over every .gitignore, .git and node_modules
// always skipped. Differs from eas-cli in corner cases (see docs/eas-prestage.md).
async function gitIgnoreMatcher(root) {
  const all = [];
  async function pre(abs, rel) {
    for (const d of await fs.promises.readdir(abs, { withFileTypes: true })) {
      if (d.name === '.git' || d.name === 'node_modules') continue;
      const r = rel ? `${rel}/${d.name}` : d.name;
      all.push(r);
      if (d.isDirectory()) await pre(path.join(abs, d.name), r);
    }
  }
  await pre(root, '');
  const ignoredSet = await checkIgnoreBatch(root, all);
  return async rels => rels.map(r => {
    const base = r.slice(r.lastIndexOf('/') + 1);
    return base === '.git' || base === 'node_modules' || ignoredSet.has(r);
  });
}

function checkIgnoreBatch(root, rels) {
  return new Promise((resolve, reject) => {
    const { spawn } = require('child_process');
    const p = spawn('git', ['-c', 'core.excludesFile=/dev/null', 'check-ignore', '--no-index', '-z', '--stdin', '-v', '-n'], { cwd: root });
    const out = [];
    p.stdout.on('data', d => out.push(d));
    p.on('error', reject);
    p.on('close', () => {
      const f = Buffer.concat(out).toString('utf8').split('\0');
      const set = new Set();
      for (let i = 0; i + 3 < f.length; i += 4) {
        const [src, , pattern, file] = [f[i], f[i + 1], f[i + 2], f[i + 3]];
        if (src && !pattern.startsWith('!')) set.add(file);
      }
      resolve(set);
    });
    p.stdin.end(rels.join('\0'));
  });
}

module.exports = { buildArchive, walk, planChunks, summary, easIgnoreMatcher, gitIgnoreMatcher, gitPartKey, FORMAT };
