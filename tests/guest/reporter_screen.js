// Runs the host's window reporter (JXA in window_streamer.cpp) under node with stub macOS APIs and checks
// that it reports the screen size again ("S <w> <h>") once the display mode changes (the host's DISPLAY
// to fit the largest monitor). Used by check_reporter.py:  node reporter_screen.js <reporter.js>
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
let tick = 0, lines = [];
function any() {                      // a callable object that answers every property with itself
  const f = function () { return p; };
  const p = new Proxy(f, { get: (t, k) => k === Symbol.toPrimitive ? () => '' : (k === 'isNil' ? () => true : p),
                           apply: () => p });
  return p;
}
const A = any();
const $ = new Proxy(function (s) { return { dataUsingEncoding: () => s }; }, {
  get(t, k) {
    if (k === 'NSScreen') return { mainScreen: { frame: { size: { width: 1920, height: 1080 } } } };
    if (k === 'NSFileHandle') return { fileHandleWithStandardOutput: { writeData: (s) => lines.push(String(s).trim()) } };
    if (k === 'CGMainDisplayID') return () => 1;
    if (k === 'CGDisplayCopyDisplayMode') return () => ({ mode: true });
    if (k === 'CGDisplayModeGetWidth') return () => tick > 40 ? 2560 : 1920;
    if (k === 'CGDisplayModeGetHeight') return () => tick > 40 ? 1440 : 1080;
    if (k === 'CGDisplayModeRelease') return () => {};
    if (k === 'CGWindowListCopyWindowInfo') return () => null;
    if (k === 'NSUTF8StringEncoding') return 4;
    return A;
  }, apply(t, self, args) { return { dataUsingEncoding: () => args[0] }; } });
const ObjC = { import() {}, bindFunction() {}, unwrap: (x) => x, deepUnwrap: () => [], castRefToObject: (x) => x };
function delay() { if (++tick > 100) throw new Error('STOP'); }
try { new Function('$', 'ObjC', 'delay', src)($, ObjC, delay); } catch (e) { if (e.message !== 'STOP') { console.error(e); process.exit(1); } }
const s = lines.filter((l) => l.startsWith('S '));
console.log(s.join(' | '));
process.exit(s.length === 2 && s[0] === 'S 1920 1080' && s[1] === 'S 2560 1440' ? 0 : 1);
