// Tests for the Mac side of `wsm dev` (src/wsm-guest/dev/wsm-dev.mjs). Linux or macOS, Node 22+, no network:
//   node --test tests/dev/*.test.mjs
// xcrun, plutil, caffeinate and macbuild are small shell stand-ins on PATH; nothing outside a temp folder is touched.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { PassThrough } from 'node:stream';
import { fileURLToPath } from 'node:url';
import * as dev from '../../src/wsm-guest/dev/wsm-dev.mjs';

const HELPER = fileURLToPath(new URL('../../src/wsm-guest/dev/wsm-dev.mjs', import.meta.url));
const tmp = () => fs.mkdtempSync(path.join(os.tmpdir(), 'wsm-dev-test.'));
const write = (f, s, mode) => { fs.mkdirSync(path.dirname(f), { recursive: true }); fs.writeFileSync(f, s); if (mode) fs.chmodSync(f, mode); };

test('names and paths from Windows are checked', () => {
  assert.ok(dev.validName('my-app_2.x'));
  for (const bad of ['', '-x', 'a b', 'a/b', '../x', '.hidden']) assert.equal(dev.validName(bad), false, bad);
  assert.ok(dev.safeRel('src/App.tsx'));
  for (const bad of ['', '/etc/passwd', '../x', 'a/../b', 'a/./b', 'a//b', 'a\\b', 'a\0b']) assert.equal(dev.safeRel(bad), false, JSON.stringify(bad));
});

test('ignore rules: segments, paths, suffixes, prefixes', () => {
  const r = new dev.Rules();
  r.add('seg', 'node_modules'); r.add('path', 'ios/build'); r.add('suffix', '.swp'); r.add('prefix', '.#');
  assert.equal(r.add('bogus', 'x'), false);
  assert.ok(r.ignored('node_modules/react/index.js'));
  assert.ok(r.ignored('packages/ui/node_modules/x.js'));
  assert.ok(r.ignored('ios/build'));
  assert.ok(r.ignored('ios/build/Foo.o'));
  assert.equal(r.ignored('ios/buildings.txt'), false);
  assert.ok(r.ignored('src/.App.tsx.swp'));
  assert.ok(r.ignored('src/.#App.tsx'));
  assert.equal(r.ignored('src/App.tsx'), false);
});

test('walk and diffTree: what to send and what only the Mac has', () => {
  const d = tmp();
  write(path.join(d, 'App.js'), 'a');
  write(path.join(d, 'src/x.js'), 'xx');
  write(path.join(d, 'node_modules/r/i.js'), 'r');
  write(path.join(d, 'old.js'), 'o');
  fs.symlinkSync(path.join(d, 'App.js'), path.join(d, 'link.js'));
  const rules = new dev.Rules(); rules.add('seg', 'node_modules');
  const mac = dev.walk(d, rules);
  assert.deepEqual([...mac.keys()].sort(), ['App.js', 'old.js', 'src/x.js']);
  const win = new Map([
    ['App.js', { ...mac.get('App.js') }],                                   // same
    ['src/x.js', { size: 3, mtime: mac.get('src/x.js').mtime }],           // size differs
    ['new.js', { size: 1, mtime: 1 }],                                      // missing
  ]);
  const { need, stale } = dev.diffTree(win, mac);
  assert.deepEqual(need, ['new.js', 'src/x.js']);
  assert.deepEqual(stale, ['old.js']);
  // A one-millisecond difference is rounding, not a change.
  const close = new Map([['App.js', { size: mac.get('App.js').size, mtime: mac.get('App.js').mtime + 1 }]]);
  assert.deepEqual(dev.diffTree(close, new Map([['App.js', mac.get('App.js')]])).need, []);
});

test('the frame reader survives any split of its input', () => {
  const payload = Buffer.from('line one\nline two\né');
  const input = Buffer.concat([
    Buffer.from('I seg node_modules\nL 2\n10 1000 a.js\n20 2000 dir/b c.js\n'),
    Buffer.from(`W ${payload.length} 1234 src/é.js\n`), payload,
    Buffer.from('D gone.js\nS 7\nC 1 ping {"x":1}\nW 0 5 empty.txt\nwhat\n'),
  ]);
  for (const step of [1, 3, 7, input.length]) {
    const got = [];
    const r = new dev.FrameReader((f) => got.push(f));
    for (let i = 0; i < input.length; i += step) r.push(input.subarray(i, i + step));
    assert.deepEqual(got.map((f) => f.type), ['I', 'L', 'W', 'D', 'S', 'C', 'W', 'bad'], `step ${step}`);
    assert.deepEqual([...got[1].entries], [['a.js', { size: 10, mtime: 1000 }], ['dir/b c.js', { size: 20, mtime: 2000 }]]);
    assert.equal(got[2].path, 'src/é.js');
    assert.equal(got[2].mtime, 1234);
    assert.deepEqual(got[2].data, payload);
    assert.equal(got[3].path, 'gone.js');
    assert.equal(got[4].seq, '7');
    assert.deepEqual(got[5], { type: 'C', id: '1', verb: 'ping', args: { x: 1 } });
    assert.equal(got[6].data.length, 0);
  }
});

test('writeFileAtomic keeps the mode, sets the time, replaces a folder', () => {
  const d = tmp();
  write(path.join(d, 'run.sh'), 'old', 0o700);
  dev.writeFileAtomic(d, 'run.sh', Buffer.from('new'), 1700000000123);
  const st = fs.statSync(path.join(d, 'run.sh'));
  assert.equal(st.mode & 0o777, 0o700);
  assert.ok(Math.abs(st.mtimeMs - 1700000000123) <= 1, String(st.mtimeMs));   // seconds as a double: within 1 ms
  dev.writeFileAtomic(d, 'tools/new.sh', Buffer.from('#!/bin/sh'), 0);
  assert.equal(fs.statSync(path.join(d, 'tools/new.sh')).mode & 0o777, 0o755);
  fs.mkdirSync(path.join(d, 'was-dir/inner'), { recursive: true });
  dev.writeFileAtomic(d, 'was-dir', Buffer.from('file now'), 0);
  assert.equal(fs.readFileSync(path.join(d, 'was-dir'), 'utf8'), 'file now');
  assert.deepEqual(fs.readdirSync(d).filter((n) => n.includes('wsmdev')), []);
});

test('eas.json profiles: extends, the simulator dev-client pick, env', () => {
  const eas = { build: {
    base: { env: { A: '1', B: '1' } },
    development: { extends: 'base', developmentClient: true, distribution: 'internal' },
    'dev-sim': { extends: 'development', ios: { simulator: true }, env: { B: '2' } },
    preview: { ios: { simulator: true } },
  } };
  const p = dev.readProfiles(eas);
  assert.deepEqual(p.find((x) => x.name === 'dev-sim'), { name: 'dev-sim', developmentClient: true, simulator: true });
  assert.deepEqual(dev.pickProfile(p), { name: 'dev-sim', devClient: true });
  assert.deepEqual(dev.pickProfile(p, 'preview'), { name: 'preview', devClient: false });
  assert.match(dev.pickProfile(p, 'development').error, /not a simulator build/);
  assert.match(dev.pickProfile(p, 'nope').error, /no build profile "nope"/);
  assert.match(dev.pickProfile(dev.readProfiles({ build: { production: {} } })).error, /developmentClient/);
  assert.deepEqual(dev.pickProfile(dev.readProfiles({ build: { a: { developmentClient: true, ios: { simulator: true } },
    simulator: { developmentClient: true, ios: { simulator: true } } } })), { name: 'simulator', devClient: true });
  assert.deepEqual(dev.envOf(eas, 'dev-sim'), { A: '1', B: '2' });
  assert.deepEqual(dev.readProfiles(null), []);
});

test('reusableArtifact follows macbuild --skip-unchanged', () => {
  const lines = [
    'app|sim|ios|aaa|/b/app-sim.tar.gz|1',
    'app|sim|ios|bbb|/b/other.tar.gz|2',
    'app|sim|android|aaa|/b/a.apk|3',
    'app|sim|ios|aaa|/b/keep.tar.gz|4',
    'app|sim|ios|ccc|/b/keep.tar.gz|5',        // keep.tar.gz now holds ccc
  ].join('\n');
  const all = () => true;
  assert.equal(dev.reusableArtifact(lines, 'app', 'sim', 'aaa', all), '/b/app-sim.tar.gz');
  assert.equal(dev.reusableArtifact(lines, 'app', 'sim', 'ccc', all), '/b/keep.tar.gz');
  assert.equal(dev.reusableArtifact(lines, 'app', 'sim', 'aaa', (f) => f !== '/b/app-sim.tar.gz'), '');
  assert.equal(dev.reusableArtifact(lines, 'app', 'other', 'aaa', all), '');
  assert.equal(dev.reusableArtifact(lines, 'app', 'sim', '', all), '');
  assert.equal(dev.reusableArtifact('', 'app', 'sim', 'aaa', all), '');
});

test('dependency installs: the package manager and the stamp', () => {
  assert.deepEqual(dev.depsCommand(['yarn.lock', 'package-lock.json']), ['yarn', 'install', '--frozen-lockfile']);
  assert.deepEqual(dev.depsCommand(['bun.lockb']), ['bun', 'install', '--frozen-lockfile']);
  assert.deepEqual(dev.depsCommand(['pnpm-lock.yaml']), ['pnpm', 'install', '--frozen-lockfile']);
  assert.deepEqual(dev.depsCommand(['package-lock.json']), ['npm', 'ci', '--no-audit', '--no-fund']);
  assert.deepEqual(dev.depsCommand([]), ['npm', 'install', '--no-audit', '--no-fund']);
  const d = tmp();
  write(path.join(d, 'package.json'), '{"dependencies":{}}');
  assert.equal(dev.depsState(d).present, false);
  fs.mkdirSync(path.join(d, 'node_modules'));
  assert.equal(dev.depsState(d).current, true, 'node_modules without a marker counts as current');
  write(path.join(d, 'node_modules/.wsm-dev-deps'), `${dev.depsStamp(d)}\n`);
  assert.equal(dev.depsState(d).current, true);
  write(path.join(d, 'package.json'), '{"dependencies":{"x":"1"}}');
  assert.equal(dev.depsState(d).current, false, 'package.json changed since the install');
});

test('simulator pick: asked, booted iPhone, booted, newest iPhone', () => {
  const list = { devices: {
    'com.apple.CoreSimulator.SimRuntime.iOS-17-5': [{ udid: 'A', name: 'iPhone 15', state: 'Shutdown', isAvailable: true }],
    'com.apple.CoreSimulator.SimRuntime.iOS-18-2': [
      { udid: 'B', name: 'iPhone 16', state: 'Shutdown', isAvailable: true },
      { udid: 'C', name: 'iPad Air', state: 'Shutdown', isAvailable: true },
      { udid: 'X', name: 'iPhone 16 Pro', state: 'Shutdown', isAvailable: false }],
    'com.apple.CoreSimulator.SimRuntime.watchOS-11-0': [{ udid: 'W', name: 'Watch', state: 'Booted' }],
  } };
  assert.equal(dev.pickSimulator(list).udid, 'B');
  assert.equal(dev.pickSimulator(list, 'iPhone 15').udid, 'A');
  assert.equal(dev.pickSimulator(list, 'C').udid, 'C');
  assert.equal(dev.pickSimulator(list, 'nothing'), null);
  list.devices['com.apple.CoreSimulator.SimRuntime.iOS-18-2'][1].state = 'Booted';
  assert.equal(dev.pickSimulator(list).udid, 'C', 'a booted iPad beats a shut-down iPhone');
  list.devices['com.apple.CoreSimulator.SimRuntime.iOS-17-5'][0].state = 'Booted';
  assert.equal(dev.pickSimulator(list).udid, 'A', 'a booted iPhone first');
  assert.equal(dev.pickSimulator({ devices: {} }), null);
});

test('dev client link, scheme pick, running app, bundle URL', () => {
  assert.equal(dev.pickScheme(['com.x.app', 'myapp', 'exp+myapp'], 'com.x.app'), 'exp+myapp');
  assert.equal(dev.pickScheme(['com.x.app', 'myapp'], 'com.x.app'), 'myapp');
  assert.equal(dev.pickScheme([], 'com.x.app'), '');
  assert.equal(dev.devClientLink('exp+myapp', 'http://10.0.2.2:8081'), 'exp+myapp://expo-development-client/?url=http%3A%2F%2F10.0.2.2%3A8081');
  assert.deepEqual(dev.schemesOf({ CFBundleURLTypes: [{ CFBundleURLSchemes: ['a', 'b'] }, {}, { CFBundleURLSchemes: ['c'] }] }), ['a', 'b', 'c']);
  const list = '123\t0\tUIKitApplication:com.x.app[a1b2][rb-legacy]\n-\t0\tcom.apple.other\n';
  assert.equal(dev.appRunning(list, 'com.x.app'), true);
  assert.equal(dev.appRunning(list, 'com.x'), false);
  assert.equal(dev.bundleUrlFrom({ launchAsset: { url: 'http://10.0.2.2:8081/index.bundle?platform=ios' } }, 'http://127.0.0.1:8081/'),
    'http://127.0.0.1:8081/index.bundle?platform=ios');
  assert.equal(dev.bundleUrlFrom({}, 'http://x'), '');
});

test('argument parsing and the project folder', () => {
  assert.deepEqual(dev.parseArgs(['session', '--name', 'a', '--flag', '--dir', '~/x']), { _: ['session'], name: 'a', flag: true, dir: '~/x' });
  const h = tmp();
  const env = { HOME: h, PATH: process.env.PATH };
  assert.equal(dev.resolveDir('app', '', env), path.join(h, 'build', 'app'));
  assert.equal(dev.resolveDir('app', '~/src/app', env), path.join(h, 'src', 'app'));
  write(path.join(h, '.config/macbuild/projects.conf'), `other|/x\napp|${h}/Documents/app\n`);
  assert.equal(dev.resolveDir('app', '', env), path.join(h, 'Documents', 'app'));
  assert.deepEqual([...dev.parseProjects('a|/p\nbad\nb|/q|r\n')], [['a', '/p'], ['b', '/q|r']]);
});

// A fake Mac: HOME, a project, macbuild with its fingerprint script, xcrun and plutil.
function fakeMac() {
  const h = tmp();
  const bin = path.join(h, 'bin');
  const proj = path.join(h, 'build', 'app');
  write(path.join(proj, 'package.json'), '{"name":"app"}');
  write(path.join(proj, 'eas.json'), JSON.stringify({ build: { sim: { developmentClient: true, ios: { simulator: true }, env: { APP_VARIANT: 'dev' } } } }));
  fs.mkdirSync(path.join(proj, 'node_modules'), { recursive: true });
  const mb = path.join(h, 'macbuild');
  // The fingerprint depends on APP_VARIANT, as an app.config.js can make it.
  write(path.join(mb, 'lib/fingerprint.mjs'), "console.log(process.env.APP_VARIANT === 'dev' ? 'a'.repeat(40) : 'b'.repeat(40));\n");
  write(path.join(mb, 'bin/macbuild'), `#!/bin/sh
if [ "$1" = add ]; then mkdir -p "$HOME/.config/macbuild"; echo "$2|$3" >> "$HOME/.config/macbuild/projects.conf"; exit 0; fi
echo "building $1 $2 $3"; echo "built: /tmp/x"
mkdir -p "$HOME/.local/share/macbuild"; echo "$1|$3|ios|${'a'.repeat(40)}|$HOME/out.tar.gz|9" >> "$HOME/.local/share/macbuild/fingerprints"
: > "$HOME/out.tar.gz"
exit "\${FAKE_BUILD_RC:-0}"
`, 0o755);
  fs.mkdirSync(bin, { recursive: true });
  fs.symlinkSync(path.join(mb, 'bin/macbuild'), path.join(bin, 'macbuild'));
  write(path.join(bin, 'xcrun'), `#!/bin/sh
case "$2" in
  list) echo '{"devices":{"com.apple.CoreSimulator.SimRuntime.iOS-18-2":[{"udid":"U1","name":"iPhone 16","state":"Booted","isAvailable":true}]}}';;
  get_app_container) [ "$4" = com.x.app ] && exit 0; exit 1;;
  spawn) [ "$4" = launchctl ] && cat "$HOME/launchctl.txt" 2>/dev/null; exit 0;;
  *) exit 0;;
esac
`, 0o755);
  // caffeinate -i -w PID: returns when PID ends (the real one is woken by the kernel; this stand-in looks).
  write(path.join(bin, 'caffeinate'), `#!/bin/sh
while [ $# -gt 0 ]; do [ "$1" = -w ] && { pid=$2; shift; }; shift; done
while kill -0 "$pid" 2>/dev/null; do sleep 0.05; done
`, 0o755);
  return { h, proj, env: { HOME: h, PATH: `${bin}:${process.env.PATH}` } };
}

test('fingerprint runs macbuild\'s script under the profile env, then falls back to @expo/fingerprint', async () => {
  const m = fakeMac();
  assert.deepEqual(await dev.fingerprint(m.proj, 'sim', m.env), { hash: 'a'.repeat(40), source: 'macbuild' });
  assert.deepEqual(await dev.fingerprint(m.proj, 'other', m.env), { hash: 'b'.repeat(40), source: 'macbuild' });
  const noMb = { HOME: m.h, PATH: '/usr/bin:/bin' };
  assert.deepEqual(await dev.fingerprint(m.proj, 'sim', noMb), { hash: '', source: '' });
  write(path.join(m.proj, 'node_modules/@expo/fingerprint/package.json'), '{"name":"@expo/fingerprint","main":"index.js"}');
  write(path.join(m.proj, 'node_modules/@expo/fingerprint/index.js'),
    "exports.createFingerprintAsync = async () => ({ hash: process.env.APP_VARIANT === 'dev' ? 'c'.repeat(40) : 'd'.repeat(40) });\n");
  assert.deepEqual(await dev.fingerprint(m.proj, 'sim', noMb), { hash: 'c'.repeat(40), source: 'expo' });
});

test('probe: the fingerprint, a reusable build and what is installed', async () => {
  const m = fakeMac();
  let p = await dev.probe({ name: 'app' }, m.env);
  assert.equal(p.ok, true);
  assert.equal(p.dir, m.proj);
  assert.equal(p.profile, 'sim');
  assert.equal(p.fingerprint, 'a'.repeat(40));
  assert.equal(p.artifact, '');
  assert.deepEqual(p.simulator, { udid: 'U1', name: 'iPhone 16', state: 'Booted' });
  assert.equal(p.installed.onSimulator, false);
  write(path.join(m.h, '.local/share/macbuild/fingerprints'), `app|sim|ios|${'a'.repeat(40)}|${m.h}/built.tar.gz|1\n`);
  write(path.join(m.h, 'built.tar.gz'), '');
  write(path.join(m.h, '.local/share/wsm/dev/app.json'), JSON.stringify({ fingerprint: 'old', udid: 'U1', bundleId: 'com.x.app', schemes: ['exp+app'] }));
  p = await dev.probe({ name: 'app' }, m.env);
  assert.equal(p.artifact, `${m.h}/built.tar.gz`);
  assert.deepEqual(p.installed, { fingerprint: 'old', udid: 'U1', bundleId: 'com.x.app', schemes: ['exp+app'], profile: '', onSimulator: true });
  assert.equal((await dev.probe({ name: 'nope' }, m.env)).exists, false);
  assert.equal((await dev.probe({ name: '../x' }, m.env)).ok, false);
});

test('build: registers with macbuild, runs it detached and follows its log', async () => {
  const m = fakeMac();
  const lines = [];
  const r = await dev.build({ name: 'app', dir: m.proj, profile: 'sim' }, (l) => lines.push(l), m.env);
  assert.deepEqual(r, { ok: true });
  assert.ok(lines.includes('building app --profile sim'), lines.join('|'));
  assert.equal(fs.readFileSync(path.join(m.h, '.config/macbuild/projects.conf'), 'utf8'), `app|${m.proj}\n`);
  const f = await dev.build({ name: 'app', dir: m.proj, profile: 'sim' }, () => {}, { ...m.env, FAKE_BUILD_RC: '3' });
  assert.equal(f.ok, false);
  assert.match(f.error, /exit 3/);
  const other = await dev.build({ name: 'app', dir: path.join(m.h, 'elsewhere'), profile: 'sim' }, () => {}, m.env);
  assert.match(other.error, /macbuild has "app" at/);
  assert.match((await dev.build({ name: 'app', dir: m.proj, profile: 'sim' }, () => {}, { HOME: m.h, PATH: '/usr/bin:/bin' })).error, /macbuild is not installed/);
});

test('session: rules, listing, writes, deletes, sync points and control', async () => {
  const m = fakeMac();
  write(path.join(m.proj, 'stale.js'), 's');
  write(path.join(m.proj, 'node_modules/keep.js'), 'k');
  const input = new PassThrough();
  let out = '';
  const done = dev.session({ name: 'app' }, { input, write: (s) => { out += s; }, env: m.env });
  const body = Buffer.from('export default 1;\n');
  input.write('I seg node_modules\n');
  input.write(`L 2\n${body.length} 1700000000000 src/App.js\n14 1 package.json\n`);
  input.write(`W ${body.length} 1700000000000 src/App.js\n`); input.write(body);
  input.write('W 1 1 ../escape.js\nx');
  input.write('W 1 1 node_modules/x.js\nx');
  input.write('D stale.js\nS 1\nC 9 ping {}\nC 10 nope {}\n');
  await new Promise((r) => setTimeout(r, 200));
  input.end();
  await done;
  const lines = out.trim().split('\n');
  assert.deepEqual(lines.slice(0, 6), ['N 2', 'package.json', 'src/App.js', 'X 2', 'eas.json', 'stale.js']);
  assert.ok(lines.includes('E refused ../escape.js'));
  assert.ok(lines.includes('E refused node_modules/x.js'));
  assert.ok(lines.some((l) => /^S 1 2 18 \d+$/.test(l)), out);
  assert.ok(lines.some((l) => l.startsWith(`R 9 {"ok":true,"version":${dev.VERSION}`)));
  assert.ok(lines.includes('R 10 {"ok":false,"error":"unknown verb nope"}'));
  assert.equal(fs.readFileSync(path.join(m.proj, 'src/App.js'), 'utf8'), 'export default 1;\n');
  assert.equal(fs.existsSync(path.join(m.proj, 'stale.js')), false);
  assert.equal(fs.existsSync(path.join(m.h, 'build/escape.js')), false);
  assert.equal(fs.existsSync(path.join(m.proj, 'node_modules/keep.js')), true);
});

test('appPid reads the simulator\'s launchctl list', () => {
  const list = 'PID\tStatus\tLabel\n-\t0\tUIKitApplication:com.x.other[a1][rb-legacy]\n4321\t0\tUIKitApplication:com.x.app[9f2e][rb-legacy]\n';
  assert.equal(dev.appPid(list, 'com.x.app'), 4321);
  assert.equal(dev.appPid(list, 'com.x.other'), 0);
  assert.equal(dev.appPid(list, 'com.x'), 0);
  assert.equal(dev.appPid('', 'com.x.app'), 0);
});

test('readyCheck: checks on triggers, one at a time, until yes', async () => {
  let calls = 0; let inFlight = 0; let maxInFlight = 0; let done = 0;
  const answers = [false, false, true];
  const trigger = dev.readyCheck(async () => {
    calls++; inFlight++; maxInFlight = Math.max(maxInFlight, inFlight);
    await new Promise((r) => setTimeout(r, 20));
    inFlight--;
    return answers.shift();
  }, () => { done++; });
  trigger(); trigger(); trigger();   // one check, and one more after it
  await new Promise((r) => setTimeout(r, 80));
  assert.equal(calls, 2);
  assert.equal(done, 0);
  trigger();
  await new Promise((r) => setTimeout(r, 40));
  assert.equal(calls, 3);
  assert.equal(done, 1);
  trigger();
  await new Promise((r) => setTimeout(r, 40));
  assert.equal(calls, 3);   // ready: no more checks
  assert.equal(maxInFlight, 1);
});

test('session: an open is followed by the app\'s state, pushed', async () => {
  const m = fakeMac();
  const { spawn } = await import('node:child_process');
  const app = spawn('sleep', ['30']);
  write(path.join(m.h, '.local/share/wsm/dev/app.json'), JSON.stringify({ udid: 'U1', bundleId: 'com.x.app', schemes: ['exp+app'] }));
  write(path.join(m.h, 'launchctl.txt'), `PID\tStatus\tLabel\n${app.pid}\t0\tUIKitApplication:com.x.app[1][rb-legacy]\n`);
  const input = new PassThrough();
  let out = '';
  const done = dev.session({ name: 'app' }, { input, write: (s) => { out += s; }, env: { ...m.env, WSM_DEV_APP_START_MS: '500' } });
  const waitFor = async (re) => { for (let i = 0; i < 100 && !re.test(out); i++) await new Promise((r) => setTimeout(r, 30)); assert.match(out, re); };
  input.write('C 1 open {"udid":"U1","url":"http://10.0.2.2:8081"}\n');
  await waitFor(/^R 1 \{"ok":true,"how":"link"\}$/m);
  await waitFor(new RegExp(`^A running ${app.pid}$`, 'm'));
  assert.doesNotMatch(out, /A stopped/);
  app.kill();
  await waitFor(/^A stopped$/m);
  // Not running at all: "A stopped" once the start-up wait is over.
  write(path.join(m.h, 'launchctl.txt'), 'PID\tStatus\tLabel\n');
  out = '';
  input.write('C 2 open {"udid":"U1","url":"http://10.0.2.2:8081"}\n');
  await waitFor(/^A stopped$/m);
  // A newer open replaces the watch: the old one says nothing.
  const app2 = spawn('sleep', ['30']);
  write(path.join(m.h, 'launchctl.txt'), `${app2.pid}\t0\tUIKitApplication:com.x.app[1][rb-legacy]\n`);
  out = '';
  input.write('C 3 open {"udid":"U1","url":"x"}\nC 4 open {"udid":"U1","url":"x"}\n');
  await waitFor(new RegExp(`^A running ${app2.pid}$`, 'm'));
  input.end();
  await done;
  app2.kill();
  await new Promise((r) => setTimeout(r, 200));
  assert.equal((out.match(/^A running/gm) || []).length, 1, out);
  assert.doesNotMatch(out, /A stopped/);   // the session ended: no watch is left to report
});

test('build: follows a build an earlier session started, to its end', async () => {
  const m = fakeMac();
  const { spawn } = await import('node:child_process');
  const p = dev.buildPaths('app', m.env);
  fs.mkdirSync(path.dirname(p.log), { recursive: true });
  const q = (x) => `'${x}'`;
  const earlier = spawn('/bin/sh', ['-c', `echo one > ${q(p.log)}; sleep 0.3; echo two >> ${q(p.log)}; printf 'three' >> ${q(p.log)}; echo 0 > ${q(p.rc)}`]);
  fs.writeFileSync(p.pid, `${earlier.pid}\n`);
  const lines = [];
  const r = await dev.build({ name: 'app', dir: m.proj, profile: 'sim' }, (l) => lines.push(l), m.env);
  assert.deepEqual(r, { ok: true });
  assert.deepEqual(lines, ['following the build that is already running', 'one', 'two', 'three']);
  assert.equal(fs.existsSync(p.pid), false);
});

test('a session that ends leaves no tail or caffeinate behind (the build keeps running)', async (t) => {
  const m = fakeMac();
  const { spawn, spawnSync } = await import('node:child_process');
  const p = dev.buildPaths('app', m.env);
  fs.mkdirSync(path.dirname(p.log), { recursive: true });
  fs.writeFileSync(p.log, 'step 1\n');
  const build = spawn('sleep', ['30']);   // a build an earlier session started
  fs.writeFileSync(p.pid, `${build.pid}\n`);
  const helper = spawn(process.execPath, [HELPER, 'session', '--name', 'app'], { env: m.env, stdio: ['pipe', 'pipe', 'inherit'] });
  t.after(() => { build.kill(); helper.kill(); spawnSync('pkill', ['-f', p.log]); });
  let out = '';
  helper.stdout.on('data', (b) => { out += b; });
  helper.stdin.write('C 1 build {"profile":"sim"}\n');
  for (let i = 0; i < 100 && !out.includes('O 1 step 1'); i++) await new Promise((r) => setTimeout(r, 30));
  assert.match(out, /^O 1 following the build that is already running$/m);
  assert.match(out, /^O 1 step 1$/m);
  const left = () => spawnSync('pgrep', ['-f', p.log], { encoding: 'utf8' }).stdout.trim() + spawnSync('pgrep', ['-f', `-w ${build.pid}$`], { encoding: 'utf8' }).stdout.trim();
  assert.notEqual(left(), '');   // tail -F and caffeinate -w are running
  helper.stdin.end();
  await new Promise((r) => helper.on('exit', r));
  for (let i = 0; i < 50 && left() !== ''; i++) await new Promise((r) => setTimeout(r, 30));
  assert.equal(left(), '');
  assert.equal(build.exitCode, null);   // the build itself is not touched
});

test('the helper runs as a program: version and usage', async () => {
  const { spawnSync } = await import('node:child_process');
  assert.equal(spawnSync(process.execPath, [HELPER, 'version'], { encoding: 'utf8' }).stdout.trim(), String(dev.VERSION));
  assert.equal(spawnSync(process.execPath, [HELPER], { encoding: 'utf8' }).status, 2);
});
