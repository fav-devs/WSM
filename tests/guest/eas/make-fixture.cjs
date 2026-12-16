#!/usr/bin/env node
'use strict';
// Builds a fixture monorepo for the EAS pre-stage tests and benchmarks (docs/eas-prestage.md).
//
//   node make-fixture.cjs <dir> [--manager pnpm|npm|bun] [--scale N] [--blobs N] [--blob-kb K]
//
// Layout (names are @acme/*):
//   apps/mobile     the Expo app: depends on ui, utils; app.json; imports them; nested .gitignore
//   apps/web        depends on ui, web-only
//   apps/admin      postinstall script (must be kept whole)
//   packages/ui     depends on tokens          packages/utils, packages/tokens
//   packages/web-only                          packages/cli (has bin, kept whole)
//   docs/, design/ (psd), media/ (mov)         root .gitignore, lockfile, workspace file
// Corner cases: an untracked file, ignored files, a tracked file that .gitignore matches, a symlink,
// an executable, a non-ASCII name, a path over 100 bytes, an empty directory, a nested .gitignore
// with a negation. --scale adds N source files per package and --blobs adds binary files (benchmarks).

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const { execFileSync } = require('child_process');

function args(argv) {
  const o = { manager: 'pnpm', scale: 3, blobs: 2, blobKb: 64, commits: 1 };
  const [dir, ...rest] = argv;
  for (let i = 0; i < rest.length; i += 2) {
    const k = rest[i].replace(/^--/, '').replace(/-(\w)/g, (_, ch) => ch.toUpperCase());
    o[k] = k === 'manager' ? rest[i + 1] : Number(rest[i + 1]);
  }
  return { dir: path.resolve(dir), ...o };
}

function write(root, rel, content, mode) {
  const p = path.join(root, rel);
  fs.mkdirSync(path.dirname(p), { recursive: true });
  fs.writeFileSync(p, content);
  if (mode) fs.chmodSync(p, mode);
}

function rand(seed, n) {   // deterministic bytes
  const out = Buffer.alloc(n);
  let h = crypto.createHash('sha256').update(seed).digest();
  for (let i = 0; i < n; i += 32) { h.copy(out, i); h = crypto.createHash('sha256').update(h).digest(); }
  return out;
}

const json = o => JSON.stringify(o, null, 2) + '\n';

function make(opts) {
  const o = { manager: 'pnpm', scale: 3, blobs: 2, blobKb: 64, commits: 1, ...opts };
  const R = o.dir;
  fs.rmSync(R, { recursive: true, force: true });
  fs.mkdirSync(R, { recursive: true });
  const pkgs = {
    'apps/mobile': { name: '@acme/mobile', dependencies: { '@acme/ui': 'workspace:*', '@acme/utils': 'workspace:*', 'expo-updates': '*' }, main: 'index.js' },
    'apps/web': { name: '@acme/web', dependencies: { '@acme/ui': 'workspace:*', '@acme/web-only': 'workspace:*' } },
    'apps/admin': { name: '@acme/admin', scripts: { postinstall: 'node scripts/setup.js' } },
    'packages/ui': { name: '@acme/ui', dependencies: { '@acme/tokens': 'workspace:^' } },
    'packages/utils': { name: '@acme/utils' },
    'packages/tokens': { name: '@acme/tokens' },
    'packages/web-only': { name: '@acme/web-only' },
    'packages/cli': { name: '@acme/cli', bin: { acme: 'bin/acme.js' } },
  };
  const root = { name: 'acme', private: true, devDependencies: {} };
  if (o.manager === 'pnpm') {
    write(R, 'pnpm-workspace.yaml', "packages:\n  - 'apps/*'\n  - \"packages/*\"\n  - '!**/test/**'\n");
    write(R, 'pnpm-lock.yaml', "lockfileVersion: '9.0'\n");
  } else {
    root.workspaces = ['apps/*', 'packages/*'];
    if (o.manager === 'bun') write(R, 'bun.lock', '{"lockfileVersion": 1}\n'); else write(R, 'package-lock.json', '{"lockfileVersion": 3}\n');
    for (const p of Object.values(pkgs)) for (const k of Object.keys(p.dependencies || {})) if (k.startsWith('@acme/')) p.dependencies[k] = '*';
  }
  write(R, 'package.json', json(root));
  write(R, '.gitignore', 'node_modules/\ndist/\n*.log\n.DS_Store\n/out\n');
  write(R, 'README.md', '# acme\n');
  write(R, 'patches/some-lib+1.0.0.patch', 'diff --git a/x b/x\n');
  for (const [dir, pj] of Object.entries(pkgs)) {
    write(R, `${dir}/package.json`, json({ version: '1.0.0', ...pj }));
    const deps = Object.keys(pj.dependencies || {}).filter(d => d.startsWith('@acme/'));
    write(R, `${dir}/src/index.ts`, deps.map(d => `import * as m${d.length} from '${d}';`).join('\n') + `\nexport const name = ${JSON.stringify(pj.name)};\n`);
    for (let i = 0; i < o.scale; i++) {
      write(R, `${dir}/src/gen/mod${i}.ts`, `// ${dir} module ${i}\n` + `export const v${i} = ${JSON.stringify(rand(`${dir}${i}`, 600).toString('base64'))};\n`.repeat(4));
    }
    write(R, `${dir}/README.md`, `# ${pj.name}\n`);
  }
  // app
  write(R, 'apps/mobile/app.json', json({ expo: { name: 'mobile', slug: 'mobile', version: '1.0.0', runtimeVersion: { policy: 'fingerprint' } } }));
  write(R, 'apps/mobile/.gitignore', 'ios/\nandroid/\n.expo/\n*.keystore\n!debug.keystore\nbuild/\n');
  write(R, 'apps/mobile/debug.keystore', 'not a real keystore\n');
  write(R, 'apps/mobile/release.keystore', 'secret\n');
  write(R, 'apps/mobile/index.js', "import './src/index';\nimport { helper } from './src/helper';\n");
  write(R, 'apps/mobile/src/helper.ts', "import { name } from '../../../packages/utils/src/index';\nexport const helper = name;\n");
  write(R, 'apps/mobile/metro.config.js', "const path = require('path');\nmodule.exports = { watchFolders: [path.resolve(__dirname, '../..')] };\n");
  write(R, 'apps/mobile/scripts/build.sh', '#!/bin/sh\necho build\n', 0o755);
  write(R, 'apps/mobile/assets/ünïcode-名前.txt', 'non-ascii name\n');
  write(R, `apps/mobile/assets/${'deep/'.repeat(14)}a-file-with-a-rather-long-name-to-pass-the-ustar-limit.txt`, 'long path\n');
  fs.symlinkSync('../src/index.ts', path.join(R, 'apps/mobile/assets/link-to-index.ts'));
  fs.mkdirSync(path.join(R, 'apps/mobile/assets/empty-dir'), { recursive: true });
  write(R, 'apps/mobile/build/output.txt', 'ignored by apps/mobile/.gitignore\n');
  write(R, 'apps/admin/scripts/setup.js', 'console.log("setup")\n');
  write(R, 'packages/cli/bin/acme.js', '#!/usr/bin/env node\n', 0o755);
  write(R, 'packages/ui/test/fixture/package.json', json({ name: '@acme/not-a-workspace' }));
  // docs, design, media
  for (let i = 0; i < Math.max(3, o.scale); i++) write(R, `docs/page-${i}.md`, `# page ${i}\n${rand(`doc${i}`, 300).toString('hex')}\n`);
  write(R, 'design/app.psd', rand('psd', 4096));
  write(R, 'media/promo.mov', rand('mov', 4096));
  write(R, 'apps/mobile/assets/mock.psd', rand('psd2', 1024));   // inside the app: kept
  for (let i = 0; i < o.blobs; i++) write(R, `apps/mobile/assets/img/blob-${i}.png`, rand(`blob${i}`, o.blobKb * 1024));
  for (let i = 0; i < o.blobs; i++) write(R, `apps/web/public/img-${i}.jpg`, rand(`web${i}`, o.blobKb * 1024));
  // fake expo-updates CLI (counts its runs) for the runtime-version cache tests
  write(R, 'apps/mobile/node_modules/expo-updates/package.json', json({ name: 'expo-updates', version: '0.0.0-fixture' }));
  write(R, 'apps/mobile/node_modules/expo-updates/bin/cli.js', `#!/usr/bin/env node
const fs = require('fs'); const path = require('path');
const counter = process.env.FAKE_RV_COUNTER; if (counter) fs.appendFileSync(counter, 'x');
const app = JSON.parse(fs.readFileSync(path.join(process.cwd(), 'app.json'), 'utf8'));
const h = require('crypto').createHash('sha256').update(JSON.stringify(app)).update(fs.readFileSync(path.join(process.cwd(), 'src/index.ts')))
  .update(process.env.APP_VARIANT || '').digest('hex');
console.log(JSON.stringify({ runtimeVersion: h, workflow: 'managed', fingerprintSources: [
  { type: 'file', filePath: 'src/index.ts', reasons: ['x'], hash: 'h' }, { type: 'dir', filePath: 'src/gen', reasons: ['x'], hash: 'h' },
  { type: 'contents', id: 'expoConfig', contents: '{}', reasons: ['expoConfig'], hash: 'h' } ] }));
`, 0o755);
  // git
  const g = (...a) => execFileSync('git', a, { cwd: R, stdio: ['ignore', 'pipe', 'pipe'], env: { ...process.env, GIT_AUTHOR_DATE: '2026-01-01T00:00:00Z', GIT_COMMITTER_DATE: '2026-01-01T00:00:00Z' } });
  g('init', '-q', '-b', 'main');
  g('config', 'user.email', 'fixture@example.invalid'); g('config', 'user.name', 'fixture'); g('config', 'core.autocrlf', 'false');
  g('add', '-A');
  write(R, 'dist/bundle.js', 'tracked although ignored\n');
  g('add', '-f', 'dist/bundle.js');
  g('commit', '-q', '-m', 'fixture');
  for (let i = 1; i < o.commits; i++) { write(R, `docs/history-${i}.md`, rand(`h${i}`, 2000).toString('hex')); g('add', '-A'); g('commit', '-q', '-m', `c${i}`); }
  // after the commit: untracked, ignored
  write(R, 'apps/mobile/src/untracked.ts', 'export const untracked = 1;\n');
  write(R, 'debug.log', 'ignored\n');
  write(R, 'apps/mobile/.expo/state.json', '{}\n');
  return R;
}

if (require.main === module) {
  const o = args(process.argv.slice(2));
  if (!process.argv[2]) { console.error('usage: make-fixture.cjs <dir> [--manager pnpm|npm|bun] [--scale N] [--blobs N] [--blob-kb K]'); process.exit(2); }
  make(o);
  console.log(o.dir);
}
module.exports = { make };
