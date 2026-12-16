'use strict';
// .easignore generator for one app in a pnpm / yarn / npm / bun workspace (docs/eas-prestage.md).
//
// When .easignore exists, eas-cli stops reading .gitignore files, so the generated file starts with
// every .gitignore rewritten as root-relative rules. Then it excludes, and only these:
//   - workspace packages the app does not depend on (directly or through other workspace packages):
//     their contents, but not their package.json, which a frozen-lockfile install still needs.
//     A package with install scripts (preinstall/install/postinstall/prepare) or `bin` is kept whole;
//   - top-level documentation and editor directories that are not workspace packages (DOC_DIRS);
//   - design and video sources outside the kept packages (MEDIA_EXT);
//   - `.git`, only with --exclude-git;
//   - extra rules given with --exclude.
// Checks (any failure: nothing is written, exit 1):
//   - the app's imports (and its kept packages' imports) name no workspace package that is excluded,
//     and no relative import or config path reaches into an excluded directory;
//   - with eas-cli's matcher (found on PATH or given with --eas-cli): the file set eas-cli would copy
//     with the new .easignore is a subset of today's, nothing under a kept package is dropped, and
//     every dropped path is explained by one of the rules above.

const fs = require('fs');
const path = require('path');
const { createRequire } = require('module');

const DOC_DIRS = ['docs', 'doc', 'documentation', 'design', 'designs', 'media', 'screenshots', '.github', '.vscode', '.idea', '.devcontainer'];
const MEDIA_EXT = ['psd', 'sketch', 'fig', 'xd', 'ai', 'mov', 'key', 'prproj', 'aep'];
const LIFECYCLE = ['preinstall', 'install', 'postinstall', 'prepare'];
const SRC_EXT = /\.(c|m)?(j|t)sx?$/;
const CONFIG_FILES = /^(metro\.config|babel\.config|app\.config|tsconfig(\.[\w-]+)?|jsconfig|react-native\.config|expo-module\.config|eas)\.(c|m)?(js|ts|json)$/;
const SKIP_DIRS = new Set(['node_modules', '.git', 'ios', 'android', 'build', 'dist', '.expo', '.turbo', 'coverage', 'Pods']);
const BUILTINS = new Set(require('module').builtinModules);

const posix = p => p.split(path.sep).join('/');

// ---- workspace graph -----------------------------------------------------------------------------

function readJsonFile(p) { try { return JSON.parse(fs.readFileSync(p, 'utf8')); } catch { return null; } }

// The `packages:` list of pnpm-workspace.yaml (plain block list, the only form pnpm documents).
function pnpmPatterns(text) {
  const out = [];
  let inPkgs = false;
  for (const raw of text.split(/\r?\n/)) {
    const line = raw.replace(/\s+#.*$/, '');
    if (/^packages\s*:/.test(line)) { inPkgs = true; const inline = line.match(/\[(.*)\]/); if (inline) { out.push(...inline[1].split(',').map(unq).filter(Boolean)); inPkgs = false; } continue; }
    if (!inPkgs) continue;
    const m = line.match(/^\s+-\s*(.+?)\s*$/);
    if (m) out.push(unq(m[1]));
    else if (/^\S/.test(line)) inPkgs = false;
  }
  return out;
}
function unq(s) { return s.trim().replace(/^['"]|['"]$/g, ''); }

function workspacePatterns(root) {
  const pnpm = path.join(root, 'pnpm-workspace.yaml');
  if (fs.existsSync(pnpm)) return { manager: 'pnpm', patterns: pnpmPatterns(fs.readFileSync(pnpm, 'utf8')) };
  const pj = readJsonFile(path.join(root, 'package.json')) || {};
  const ws = Array.isArray(pj.workspaces) ? pj.workspaces : (pj.workspaces && pj.workspaces.packages) || [];
  const manager = fs.existsSync(path.join(root, 'bun.lock')) || fs.existsSync(path.join(root, 'bun.lockb')) ? 'bun'
    : fs.existsSync(path.join(root, 'yarn.lock')) ? 'yarn' : 'npm';
  return { manager, patterns: ws };
}

function globToRegex(glob) {
  let g = glob.replace(/^\.\//, '').replace(/\/+$/, '');
  let re = '';
  for (let i = 0; i < g.length; i++) {
    const c = g[i];
    if (c === '*' && g[i + 1] === '*') {
      if (g[i + 2] === '/') { re += '(?:.*/)?'; i += 2; } else { re += '.*'; i += 1; }
    } else if (c === '*') re += '[^/]*';
    else if (c === '?') re += '[^/]';
    else re += c.replace(/[.+^${}()|[\]\\]/g, '\\$&');
  }
  return new RegExp(`^${re}$`);
}

function listDirs(root, maxDepth = 8) {
  const out = [];
  const visit = (rel, depth) => {
    if (depth > maxDepth) return;
    let ents;
    try { ents = fs.readdirSync(path.join(root, rel), { withFileTypes: true }); } catch { return; }
    for (const e of ents) {
      if (!e.isDirectory() || e.name === 'node_modules' || e.name === '.git') continue;
      const r = rel ? `${rel}/${e.name}` : e.name;
      out.push(r);
      visit(r, depth + 1);
    }
  };
  visit('', 0);
  return out;
}

function workspaceGraph(root) {
  const { manager, patterns } = workspacePatterns(root);
  const inc = patterns.filter(p => !p.startsWith('!')).map(globToRegex);
  const exc = patterns.filter(p => p.startsWith('!')).map(p => globToRegex(p.slice(1)));
  const pkgs = new Map();   // name -> pkg
  const byDir = new Map();
  const dirs = inc.length ? listDirs(root) : [];
  for (const d of dirs) {
    if (!inc.some(r => r.test(d)) || exc.some(r => r.test(d))) continue;
    const pj = readJsonFile(path.join(root, d, 'package.json'));
    if (!pj) continue;
    const pkg = {
      name: pj.name || `(unnamed ${d})`, dir: d, json: pj,
      deps: { ...pj.dependencies, ...pj.devDependencies, ...pj.peerDependencies, ...pj.optionalDependencies },
      installScripts: LIFECYCLE.filter(s => pj.scripts && pj.scripts[s]),
      hasBin: !!pj.bin,
    };
    pkgs.set(pkg.name, pkg);
    byDir.set(d, pkg);
  }
  const rootJson = readJsonFile(path.join(root, 'package.json')) || {};
  return { manager, patterns, pkgs, byDir, rootJson };
}

// Workspace packages the app needs: its dependencies of every kind, followed through workspace
// packages, plus file:/link:/portal: paths that land on a workspace package.
function closure(graph, appDir, extraStarts = []) {
  const app = graph.byDir.get(appDir);
  if (!app) throw new Error(`${appDir} is not a workspace package (patterns: ${graph.patterns.join(', ') || 'none'})`);
  const keep = new Map([[app.name, { pkg: app, via: [] }]]);
  const via = new Map([[app.name, []], ...extraStarts.map(p => [p.name, [p.name]])]);
  const queue = [app, ...extraStarts];
  while (queue.length) {
    const p = queue.shift();
    for (const [name, spec] of Object.entries(p.deps)) {
      let target = graph.pkgs.get(name);
      const m = typeof spec === 'string' && spec.match(/^(?:file|link|portal):(.+)$/);
      if (m) target = graph.byDir.get(posix(path.normalize(path.join(p.dir, m[1])))) || target;
      if (!target || keep.has(target.name) || target === app) continue;
      const v = keep.has(p.name) ? [...keep.get(p.name).via, p.name] : via.get(p.name);
      keep.set(target.name, { pkg: target, via: v });
      queue.push(target);
    }
  }
  return keep;
}

// ---- import scan -----------------------------------------------------------------------------------

function sourceFiles(root, dir) {
  const out = [];
  const visit = rel => {
    let ents;
    try { ents = fs.readdirSync(path.join(root, rel), { withFileTypes: true }); } catch { return; }
    for (const e of ents) {
      const r = `${rel}/${e.name}`;
      if (e.isDirectory()) { if (!SKIP_DIRS.has(e.name)) visit(r); }
      else if (e.isFile() && (SRC_EXT.test(e.name) || CONFIG_FILES.test(e.name))) out.push(r);
    }
  };
  visit(dir);
  return out;
}

const SPEC_RE = /(?:\bfrom\s*|\bimport\s*\(\s*|\brequire(?:\.resolve)?\s*\(\s*|^\s*import\s+|\bexport\s+\*\s+from\s*)['"]([^'"\n]+)['"]/gm;
const PATHLIKE_RE = /['"](\.\.?\/[^'"\n]*)['"]/g;

function bareName(spec) {
  if (spec.startsWith('node:') || spec.startsWith('.') || spec.startsWith('/')) return null;
  const parts = spec.split('/');
  if (spec.startsWith('@')) return parts.length >= 2 && parts[0].length > 1 ? `${parts[0]}/${parts[1]}` : null;
  return BUILTINS.has(parts[0]) ? null : parts[0];
}

function scanImports(root, dirs) {
  const bare = [];      // { name, file }
  const paths = [];     // { target (root-relative), file, spec }
  for (const d of dirs) {
    for (const f of sourceFiles(root, d)) {
      let text;
      try { text = fs.readFileSync(path.join(root, f), 'utf8'); } catch { continue; }
      if (text.length > 2 << 20) continue;
      const isConfig = CONFIG_FILES.test(path.basename(f));
      let m;
      SPEC_RE.lastIndex = 0;
      while ((m = SPEC_RE.exec(text))) {
        const name = bareName(m[1]);
        if (name) bare.push({ name, file: f });
        else if (m[1].startsWith('.')) paths.push({ target: posix(path.normalize(path.join(path.dirname(f), m[1]))), file: f, spec: m[1] });
      }
      if (isConfig) {
        PATHLIKE_RE.lastIndex = 0;
        while ((m = PATHLIKE_RE.exec(text))) paths.push({ target: posix(path.normalize(path.join(path.dirname(f), m[1]))), file: f, spec: m[1] });
        if (/tsconfig|jsconfig/.test(f)) {
          const ext = text.match(/"extends"\s*:\s*"([^"]+)"/);
          if (ext && bareName(ext[1])) bare.push({ name: bareName(ext[1]), file: f });
        }
      }
    }
  }
  return { bare, paths };
}

// ---- .gitignore files as root-relative rules --------------------------------------------------------

function findGitignores(root) {
  const out = [];
  const visit = rel => {
    let ents;
    try { ents = fs.readdirSync(path.join(root, rel), { withFileTypes: true }); } catch { return; }
    for (const e of ents) {
      if (e.name === 'node_modules' || e.name === '.git') continue;
      const r = rel ? `${rel}/${e.name}` : e.name;
      if (e.isDirectory()) visit(r);
      else if (e.name === '.gitignore') out.push(r);
    }
  };
  visit('');
  return out.sort((a, b) => a.length - b.length || (a < b ? -1 : 1));
}

// One .gitignore line from directory `dir` ('' for the root), rewritten for a root .easignore.
function rewriteRule(line, dir) {
  let l = line.replace(/\r$/, '');
  if (!l.trim() || l.startsWith('#')) return null;
  if (!/\\\s$/.test(l)) l = l.replace(/\s+$/, '');
  if (!dir) return l;
  let neg = '';
  if (l.startsWith('!')) { neg = '!'; l = l.slice(1); }
  const dirOnly = l.endsWith('/');
  const body = dirOnly ? l.slice(0, -1) : l;
  const anchored = body.includes('/');
  const rel = anchored ? `${dir}/${body.replace(/^\//, '')}` : `${dir}/**/${body}`;
  return `${neg}/${rel}${dirOnly ? '/' : ''}`;
}

function gitignoreSection(root) {
  const lines = [];
  for (const f of findGitignores(root)) {
    const dir = path.posix.dirname(f) === '.' ? '' : path.posix.dirname(f);
    const rules = fs.readFileSync(path.join(root, f), 'utf8').split('\n').map(l => rewriteRule(l, dir)).filter(Boolean);
    if (!rules.length) continue;
    lines.push(`# from ${f}`, ...rules, '');
  }
  return lines;
}

// ---- the plan ---------------------------------------------------------------------------------------

function isUnder(p, dir) { return p === dir || p.startsWith(dir + '/'); }

function plan({ root, appDir, excludeGit = false, extraExcludes = [], keepPaths = [], forceExclude = [] }) {
  root = path.resolve(root);
  appDir = posix(path.relative(root, path.resolve(root, appDir)));
  const graph = workspaceGraph(root);
  // Packages kept whole bring their own dependencies along, which can keep more packages whole.
  let keep = closure(graph, appDir);
  let keptWhole = [];    // { name, dir, reason }
  for (;;) {
    const keptDirs = [...keep.values()].map(k => k.pkg.dir);
    keptWhole = [];
    for (const pkg of graph.pkgs.values()) {
      if (keep.has(pkg.name)) continue;
      if (keptDirs.some(k => isUnder(k, pkg.dir)) || keepPaths.some(k => isUnder(k, pkg.dir) || isUnder(pkg.dir, k))) {
        keptWhole.push({ name: pkg.name, dir: pkg.dir, pkg, reason: 'holds a kept package or a --keep path' });
      } else if (!forceExclude.includes(pkg.name) && (pkg.installScripts.length || pkg.hasBin)) {
        keptWhole.push({ name: pkg.name, dir: pkg.dir, pkg, reason: pkg.installScripts.length ? `install scripts: ${pkg.installScripts.join(', ')}` : 'has bin' });
      }
    }
    const next = closure(graph, appDir, keptWhole.map(k => k.pkg));
    if (next.size === keep.size) break;
    keep = next;
  }
  const keptDirs = [...keep.values()].map(k => k.pkg.dir);
  const problems = [];
  const excluded = [];     // { kind, path, rules, reason }
  const whole = new Set(keptWhole.map(k => k.name));
  for (const pkg of graph.pkgs.values()) {
    if (keep.has(pkg.name) || whole.has(pkg.name)) continue;
    excluded.push({ kind: 'package', path: pkg.dir, name: pkg.name, rules: [`/${pkg.dir}/*`, `!/${pkg.dir}/package.json`], reason: 'not a dependency of the app' });
  }
  const pkgDirs = [...graph.byDir.keys()];
  for (const d of DOC_DIRS) {
    if (!fs.existsSync(path.join(root, d)) || !fs.statSync(path.join(root, d)).isDirectory()) continue;
    if (pkgDirs.some(p => isUnder(p, d)) || keepPaths.some(k => isUnder(k, d))) continue;
    excluded.push({ kind: 'doc', path: d, rules: [`/${d}/`], reason: 'documentation / editor files' });
  }
  const mediaRules = MEDIA_EXT.map(e => `*.${e}`);
  const reKeep = [...new Set([...keptDirs, ...keptWhole.map(k => k.dir), ...keepPaths])].filter(Boolean)
    .flatMap(d => MEDIA_EXT.map(e => `!/${d}/**/*.${e}`));
  excluded.push({ kind: 'media', path: '*', rules: [...mediaRules, ...reKeep], reason: `design/video sources (${MEDIA_EXT.join(', ')}) outside kept packages` });
  if (excludeGit) excluded.push({ kind: 'git', path: '.git', rules: ['/.git'], reason: '--exclude-git' });
  for (const r of extraExcludes) excluded.push({ kind: 'extra', path: r, rules: [r], reason: '--exclude' });

  // imports of the app and of every kept package
  const scanDirs = [...new Set([...keptDirs, ...keptWhole.map(k => k.dir)])];
  const { bare, paths } = scanImports(root, scanDirs);
  const excludedPkgs = new Map(excluded.filter(e => e.kind === 'package').map(e => [e.name, e]));
  const imported = new Set();
  for (const b of bare) {
    if (graph.pkgs.has(b.name)) imported.add(b.name);
    const ex = excludedPkgs.get(b.name);
    if (ex) problems.push(`${b.file} imports ${b.name} (${ex.path}), which is not in the dependencies of a kept package; add it to package.json or pass --keep ${ex.path}`);
  }
  const blockedDirs = excluded.filter(e => e.kind === 'package' || e.kind === 'doc').map(e => e.path);
  for (const p of paths) {
    if (p.target.startsWith('..')) { problems.push(`${p.file}: '${p.spec}' points outside the repository`); continue; }
    const hit = blockedDirs.find(d => isUnder(p.target, d) && !(excludedPkgs.has(graph.byDir.get(d)?.name) && p.target === `${d}/package.json`));
    if (hit) problems.push(`${p.file}: '${p.spec}' reaches into excluded ${hit}; pass --keep ${hit} or remove the reference`);
  }
  const text = render({ root, appDir, graph, keep, excluded, keptWhole });
  return { root, appDir, manager: graph.manager, keep, keptWhole, excluded, problems, imported, text };
}

function render({ root, appDir, graph, keep, excluded, keptWhole }) {
  const lines = [
    '# Generated by `wsmg eas easignore` (src/wsm-guest/eas, docs/eas-prestage.md). Do not edit:',
    `# regenerate after changing workspace dependencies. App: ${appDir} (${graph.manager} workspace).`,
    `# Kept workspace packages: ${[...keep.keys()].join(', ')}`,
    ...keptWhole.map(k => `# Kept whole: ${k.name} (${k.reason})`),
    '#',
    '# eas-cli reads no .gitignore while .easignore exists; these are the .gitignore rules, root-relative.',
    '',
    ...gitignoreSection(root),
    '# ---- exclusions ----',
  ];
  for (const e of excluded) lines.push(`# ${e.kind}: ${e.path}${e.name ? ` (${e.name})` : ''}: ${e.reason}`, ...e.rules);
  return lines.join('\n') + '\n';
}
const generate = plan;

// ---- verification with eas-cli's matcher -----------------------------------------------------------

function loadIgnoreLib(easCliDir) {
  const req = createRequire(path.join(easCliDir, 'package.json'));
  return req('ignore');
}

// eas-cli's Ignore (vcs/local.js) as a mapping list, built the way initIgnoreAsync builds it.
function easMapping(ignoreLib, root, easignoreText) {
  const defaults = ['', ignoreLib().add('\n.git\nnode_modules\n')];
  if (easignoreText !== null) return [defaults, ['', ignoreLib().add(easignoreText)]];
  return [defaults, ...findGitignores(root).map(f => [f.slice(0, f.length - '.gitignore'.length), ignoreLib().add(fs.readFileSync(path.join(root, f), 'utf8'))])];
}

function matches(mapping, rel) {
  for (const [prefix, ig] of mapping) if (rel.startsWith(prefix) && ig.ignores(rel.slice(prefix.length))) return true;
  return false;
}

// Paths fs.cp would copy (eas-cli's makeShallowCopyAsync), as a Set of root-relative paths.
function copiedSet(root, mapping) {
  const out = new Set();
  const visit = rel => {
    for (const e of fs.readdirSync(path.join(root, rel), { withFileTypes: true })) {
      const r = rel ? `${rel}/${e.name}` : e.name;
      if (matches(mapping, r)) continue;
      out.add(r);
      if (e.isDirectory()) visit(r);
    }
  };
  visit('');
  return out;
}

function verify(result, easCliDir) {
  const ignoreLib = loadIgnoreLib(easCliDir);
  const { root } = result;
  const existing = path.join(root, '.easignore');
  const current = fs.existsSync(existing) ? fs.readFileSync(existing, 'utf8') : null;
  // "Before" is what eas-cli copies today without our file: the .gitignore mode.
  const before = copiedSet(root, easMapping(ignoreLib, root, current !== null && !current.startsWith('# Generated by `wsmg eas easignore`') ? current : null));
  const after = copiedSet(root, easMapping(ignoreLib, root, result.text));
  const added = [...after].filter(p => !before.has(p));
  const removed = [...before].filter(p => !after.has(p));
  const keptDirs = [...result.keep.values()].map(k => k.pkg.dir).concat(result.keptWhole.map(k => k.dir));
  const problems = [];
  if (added.length) problems.push(`the .easignore would ADD ${added.length} path(s) eas-cli leaves out today: ${added.slice(0, 10).join(', ')}`);
  const lostInKept = removed.filter(p => keptDirs.some(d => d && isUnder(p, d)) && !p.endsWith('/.git') && p !== '.git');
  if (lostInKept.length) problems.push(`${lostInKept.length} path(s) under kept packages would be dropped: ${lostInKept.slice(0, 10).join(', ')}`);
  const byRule = new Map();
  const unexplained = [];
  for (const p of removed) {
    const e = result.excluded.find(x => (x.kind === 'package' || x.kind === 'doc' || x.kind === 'git') ? isUnder(p, x.path)
      : x.kind === 'media' ? MEDIA_EXT.some(ext => p.toLowerCase().endsWith(`.${ext}`))
        : x.kind === 'extra');
    if (!e) { unexplained.push(p); continue; }
    const k = `${e.kind}: ${e.path}`;
    byRule.set(k, (byRule.get(k) || 0) + 1);
  }
  if (unexplained.length) problems.push(`${unexplained.length} dropped path(s) match no exclusion rule: ${unexplained.slice(0, 10).join(', ')}`);
  for (const k of result.keep.values()) {
    const pj = k.pkg.dir ? `${k.pkg.dir}/package.json` : 'package.json';
    if (!after.has(pj)) problems.push(`kept package ${k.pkg.name}: ${pj} would not be in the archive`);
  }
  for (const e of result.excluded.filter(x => x.kind === 'package')) {
    if (before.has(`${e.path}/package.json`) && !after.has(`${e.path}/package.json`)) problems.push(`${e.path}/package.json must stay (lockfile installs)`);
  }
  const files = s => [...s].filter(p => { try { return !fs.lstatSync(path.join(root, p)).isDirectory(); } catch { return false; } });
  const bytes = list => list.reduce((n, p) => { try { return n + fs.lstatSync(path.join(root, p)).size; } catch { return n; } }, 0);
  const removedFiles = files(removed);
  return {
    problems, byRule, removedFiles,
    before: files(before).length, after: files(after).length, removedBytes: bytes(removedFiles),
  };
}

module.exports = { generate, verify, workspaceGraph, closure, pnpmPatterns, globToRegex, rewriteRule, scanImports, bareName, findGitignores, copiedSet, easMapping, loadIgnoreLib, DOC_DIRS, MEDIA_EXT };
