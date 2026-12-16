#pragma once
// `wsm build`'s helper in macOS (docs/wsm-build.md): a Python script wsm.exe sends on ssh's stdin (`python3 - MODE ...`).
// It only moves bytes; every decision is made on Windows by wsm/mac_build.hpp. MacBuild needs /usr/bin/python3 itself
// (lib/eas_pty.py), so it is there wherever MacBuild works. Output: one "##TAG <unix ms> <rest>" line per event.
//
//   probe [MACBUILD]                 ##PROBE {json}: arch, load, panics, adaptive memory, CAS, fast.xcconfig, plugin, eas-cli
//   history PROJECT|- N              ##H {"id","meta":"<meta.json>","marks":[phase stamps, phase summary]} per build, ##END
//   run MACBUILD PROJECT [ARGS...]   starts MacBuild in its own session (it outlives a lost connection), then follows it:
//                                    ##START {pid,out}  ##ID {id,log,pid,meta}  ##L <build.log line>  ##O <MacBuild output>
//                                    ##HB {load,memory} every WSM_BUILD_BEAT_S (10) s  ##ARCH <sdk> <arch>  ##EXIT <code>
//   attach ID SKIP_LOG SKIP_OUT [OUT] follows a running build again after a lost connection (lines already read skipped)
//   cancel PID                       SIGINT to a MacBuild build (MacBuild records it as cancelled): ##CANCEL
//
// The text is split in pieces under MSVC's 16 KB limit for one string literal.
#include <string>

namespace wsm::runtime::macbuild {

inline const std::string& driver_py() {
    static const std::string s = std::string(R"PY(import glob, json, os, re, shutil, signal, subprocess, sys, time

HOME = os.path.expanduser('~')
BUILDS = os.environ.get('MACBUILD_DATA') or os.path.join(HOME, '.local/share/macbuild/builds')
STATE = os.path.join(HOME, '.cache/wsm-build')
BEAT = float(os.environ.get('WSM_BUILD_BEAT_S') or 10)
STAMP = re.compile(r'^\[[A-Z][A-Z_]{3,}\] \d{4}-\d\d-\d\dT\d\d:\d\d:\d\d')
MEMORY = os.environ.get('WSM_MEMORY_JSON') or '/Library/Application Support/WSM/memory.json'
SKIP_DIRS = {'node_modules', 'Pods', '.git', 'Products', 'Index.noindex', 'ModuleCache.noindex', 'SourcePackages', 'Logs'}


def now():
    return int(time.time() * 1000)


def emit(tag, rest=''):
    sys.stdout.buffer.write(('##%s %d %s\n' % (tag, now(), rest)).encode('utf-8', 'replace'))
    sys.stdout.buffer.flush()


def sh(cmd, timeout=30):
    try:
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout).stdout.strip()
    except Exception:
        return ''


def read(path, limit=1 << 20):
    try:
        with open(path, 'r', errors='replace') as f:
            return f.read(limit)
    except Exception:
        return ''


def load_json(path):
    try:
        return json.loads(read(path))
    except Exception:
        return None


def expand(v):
    v = v.strip().strip('"').strip("'")
    v = v.replace('${HOME}', HOME).replace('$HOME', HOME).replace('$(HOME)', HOME)
    return os.path.expanduser(v)


def boot_s():
    m = re.search(r'sec = (\d+)', sh(['sysctl', '-n', 'kern.boottime']))
    if m:
        return int(m.group(1))
    m = re.search(r'^btime (\d+)', read('/proc/stat'), re.M)
    return int(m.group(1)) if m else -1


def memory():
    m = load_json(MEMORY)
    if not isinstance(m, dict):
        return None
    keys = ('enabled', 'active', 'used_mib', 'allowance_mib', 'total_mib', 'shrinks', 'grows', 'pressure', 'action')
    return {k: m[k] for k in keys if k in m}


def find_pkg(start, name, levels=8):
    p = os.path.realpath(start)
    if os.path.isfile(p):
        p = os.path.dirname(p)
    for _ in range(levels):
        pkg = load_json(os.path.join(p, 'package.json'))
        if isinstance(pkg, dict) and pkg.get('name') == name:
            return p, str(pkg.get('version') or '')
        parent = os.path.dirname(p)
        if parent == p:
            break
        p = parent
    return '', ''


def macbuild_root(macbuild):
    p = os.path.realpath(macbuild) if macbuild else os.path.join(HOME, '.macbuild/bin/macbuild')
    return os.path.dirname(os.path.dirname(p))


def plugin_setting():
    env_file = os.path.join(HOME, '.config/macbuild/env')
    for line in read(env_file).splitlines():
        m = re.match(r'\s*(?:export\s+)?EAS_LOCAL_BUILD_PLUGIN_PATH=(.*)$', line)
        if m and expand(m.group(1)):
            return expand(m.group(1)), '~/.config/macbuild/env'
    if os.environ.get('EAS_LOCAL_BUILD_PLUGIN_PATH'):
        return os.environ['EAS_LOCAL_BUILD_PLUGIN_PATH'], 'the login shell'
    if os.path.exists('/bin/zsh'):
        v = sh(['/bin/zsh', '-ic', 'print -r -- "$EAS_LOCAL_BUILD_PLUGIN_PATH"'], 15).splitlines()
        if v and v[-1].strip():
            return v[-1].strip(), '~/.zshrc (interactive shells)'
    return '', ''


def eas_cli():
    extra = glob.glob(os.path.join(HOME, '.nvm/versions/node/*/bin')) + ['/opt/homebrew/bin', '/usr/local/bin', os.path.join(HOME, '.local/bin')]
    path = os.pathsep.join([os.environ.get('PATH', '')] + extra)
    exe = shutil.which('eas', path=path)
    if not exe:
        return {}
    root, version = find_pkg(exe, 'eas-cli')
    want = ''
    if root:
        files = [os.path.join(root, 'build/build/local.js')] + glob.glob(os.path.join(root, 'build/**/*.js'), recursive=True)[:400]
        for f in files:
            m = re.search(r'PLUGIN_PACKAGE_VERSION\s*=\s*[\'"]([^\'"]+)[\'"]', read(f, 4 << 20))
            if m:
                want = m.group(1)
                break
    return {'path': exe, 'version': version, 'plugin_version': want}


def du_kb(path):
    if not os.path.exists(path):
        return 0
    out = sh(['du', '-sk', path], 120).split()
    return int(out[0]) if out and out[0].isdigit() else -1


def probe(macbuild=''):
    root = macbuild_root(macbuild)
    mb = macbuild or os.path.join(root, 'bin/macbuild')
    xc_path = os.path.join(root, 'lib/fast.xcconfig')
    xc = {}
    for line in read(xc_path).splitlines():
        m = re.match(r'\s*([A-Z_]+)\s*=\s*(.*?)\s*$', line)
        if m:
            xc[m.group(1)] = m.group(2)
    cas = expand(xc.get('COMPILATION_CACHE_CAS_PATH', '$(HOME)/.cache/macbuild/xcode-cache'))
    panics = []
    for d in ('/Library/Logs/DiagnosticReports', '/Library/Logs/DiagnosticReports/Retired'):
        for f in glob.glob(os.path.join(d, '*.panic')):
            try:
                panics.append([os.path.basename(f), int(os.path.getmtime(f))])
            except OSError:
                pass
    arm = sh(['sysctl', '-n', 'hw.optional.arm64'])
    pl_path, pl_source = plugin_setting()
    pl_version = find_pkg(pl_path, 'eas-cli-local-build-plugin')[1] if pl_path else ''
    try:
        load = list(os.getloadavg())
    except OSError:
        load = [-1, -1, -1]
    return {
        'now_ms': now(), 'boot_s': boot_s(), 'arch': os.uname().machine, 'cpu': sh(['sysctl', '-n', 'machdep.cpu.brand_string']),
        'arm64_capable': int(arm) if arm.isdigit() else -1, 'ncpu': os.cpu_count() or 0, 'load': load, 'panics': panics,
        'memory': memory(), 'cas': {'path': cas, 'kb': du_kb(cas)},
        'xcconfig': {'path': xc_path if os.path.exists(xc_path) else '', 'caching': xc.get('COMPILATION_CACHE_ENABLE_CACHING', '')},
        'plugin': {'path': pl_path, 'source': pl_source, 'version': pl_version}, 'eas': eas_cli(),
        'macbuild': {'path': mb, 'exists': os.access(mb, os.X_OK)},
    }
)PY") + std::string(R"PY(

def marks_of(log):
    out, summary = [], False
    try:
        with open(log, 'rb') as f:
            for raw in f:
                line = raw.decode('utf-8', 'replace').rstrip('\r\n')
                if summary:
                    out.append(line)
                    if line.strip().startswith('total'):
                        summary = False
                elif STAMP.match(line):
                    out.append(line)
                elif line.startswith('macbuild: phase times'):
                    out.append(line)
                    summary = True
    except OSError:
        pass
    return out


def history(project, n):
    count = 0
    for meta_path in sorted(glob.glob(os.path.join(BUILDS, '*', 'meta.json')), reverse=True):
        text = read(meta_path)
        try:
            m = json.loads(text)
        except Exception:
            continue
        if project != '-' and m.get('project') != project:
            continue
        emit('H', json.dumps({'id': m.get('id', ''), 'meta': text, 'marks': marks_of(os.path.join(os.path.dirname(meta_path), 'build.log'))}))
        count += 1
        if count >= n:
            break
    emit('END')


def find_meta(pid, since_ms):
    for meta_path in glob.glob(os.path.join(BUILDS, '*', 'meta.json')):
        try:
            if os.path.getmtime(meta_path) * 1000 < since_ms - 5000:
                continue
        except OSError:
            continue
        m = load_json(meta_path)
        if isinstance(m, dict) and m.get('pid') == pid:
            return meta_path, m
    return None, None


def scan_archs(meta, budget_s=3.0):
    roots = []
    w = os.path.join(HOME, '.cache/macbuild', 'work-%s-%s-%s' % (meta.get('project'), meta.get('platform') or 'ios', meta.get('profile')))
    if os.path.isdir(w):
        roots.append(w)
    else:
        tmp = sorted(glob.glob(os.path.join(os.environ.get('TMPDIR') or '/tmp', 'macbuild-work.*')), key=lambda p: os.path.getmtime(p))
        roots += tmp[-1:]
    found, t_end = set(), time.time() + budget_s
    for root in roots:
        for dirpath, dirnames, _ in os.walk(root):
            if time.time() > t_end:
                return found
            if os.path.basename(dirpath) == 'Objects-normal':
                sdk = os.path.basename(os.path.dirname(os.path.dirname(dirpath))).split('-')[-1]
                for a in dirnames:
                    found.add((sdk, a))
                dirnames[:] = []
                continue
            dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS and not d.endswith(('.app', '.framework', '.xcassets', '.bundle', '.dSYM', '.swiftmodule'))]
    return found


class Tail:
    def __init__(self, path, tag, skip):
        self.path, self.tag, self.skip, self.f, self.pos, self.carry = path, tag, skip, None, 0, b''

    def pump(self, final=False):
        if not self.path:
            return []
        try:
            if self.f is None:
                self.f = open(self.path, 'rb')
            size = os.fstat(self.f.fileno()).st_size
            if size < self.pos:   # truncated (MacBuild clears the log once it holds the build lock)
                self.pos, self.carry = 0, b''
            self.f.seek(self.pos)
            data = self.f.read(1 << 20)
            self.pos += len(data)
        except OSError:
            return []
        buf = self.carry + data
        lines = buf.split(b'\n')
        self.carry = lines.pop()
        if final and self.carry:
            lines.append(self.carry)
            self.carry = b''
        out = []
        for raw in lines:
            if self.skip > 0:
                self.skip -= 1
                continue
            text = raw.decode('utf-8', 'replace').rstrip('\r')
            out.append(text[:4000])
            emit(self.tag, text[:4000])
        return out


def alive(pid, proc):
    if proc is not None:
        return proc.poll() is None
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def follow(pid, out_path, meta_path, meta, skip_log, skip_out, proc=None, since_ms=0):
    out = Tail(out_path, 'O', skip_out)
    log = Tail(os.path.join(os.path.dirname(meta_path), 'build.log') if meta_path else '', 'L', skip_log)
    deadline = now() + 120000
    last_beat = last_arch = 0
    archs, fastlane = set(), False
    if meta_path:
        emit('ID', json.dumps({'id': meta.get('id'), 'log': log.path, 'pid': pid, 'meta': meta}))
    while True:
        running = alive(pid, proc)
        if not meta_path and now() < deadline:
            meta_path, meta = find_meta(pid, since_ms)
            if meta_path:
                log = Tail(os.path.join(os.path.dirname(meta_path), 'build.log'), 'L', skip_log)
                emit('ID', json.dumps({'id': meta.get('id'), 'log': log.path, 'pid': pid, 'meta': meta}))
        out.pump(not running)
        for line in log.pump(not running):
            if 'RUN_FASTLANE' in line:
                fastlane = True
        t = now()
        if t - last_beat >= BEAT * 1000:
            last_beat = t
            try:
                load = list(os.getloadavg())
            except OSError:
                load = [-1, -1, -1]
            emit('HB', json.dumps({'load': load, 'memory': memory()}))
        if meta and fastlane and (t - last_arch >= BEAT * 3000 or not running):
            last_arch = t
            for sdk, a in sorted(scan_archs(meta) - archs):
                archs.add((sdk, a))
                emit('ARCH', '%s %s' % (sdk, a))
        if not running:
            break
        time.sleep(0.2)
    if proc is not None:
        code = proc.returncode
    else:
        code, status = 1, ''
        for _ in range(50):
            status = (load_json(meta_path) or {}).get('status', '') if meta_path else ''
            if status not in ('running', 'queued', 'cancelling'):
                break
            time.sleep(0.2)
        code = 0 if status in ('success', 'skipped') else 130 if status == 'cancelled' else 1
    emit('EXIT', str(code))
    return code


def default_signals():
    # MacBuild traps INT (a cancel) and TERM; a shell can't trap a signal ignored when it started, and ours may have
    # been started that way (a background job).
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, signal.SIG_DFL)


def run(macbuild, project, args):
    if not os.access(macbuild, os.X_OK):
        emit('ERR', 'MacBuild is not installed in macOS: %s not found (https://github.com/fav-devs/macbuild)' % macbuild)
        emit('EXIT', '2')
        return 2
    os.makedirs(STATE, exist_ok=True)
    for old in glob.glob(os.path.join(STATE, 'out-*.log')):
        try:
            if os.path.getmtime(old) < time.time() - 7 * 86400:
                os.remove(old)
        except OSError:
            pass
    t0 = now()
    out_path = os.path.join(STATE, 'out-%d-%d.log' % (t0, os.getpid()))
    with open(out_path, 'wb') as o:
        proc = subprocess.Popen([macbuild, project] + args, stdin=subprocess.DEVNULL, stdout=o, stderr=subprocess.STDOUT,
                                start_new_session=True, cwd=HOME, preexec_fn=default_signals)
    emit('START', json.dumps({'pid': proc.pid, 'out': out_path}))
    return follow(proc.pid, out_path, None, None, 0, 0, proc, t0)


def attach(build_id, skip_log, skip_out, out_path):
    meta_path = os.path.join(BUILDS, build_id, 'meta.json')
    meta = load_json(meta_path)
    if not isinstance(meta, dict):
        emit('ERR', 'no build %s in %s' % (build_id, BUILDS))
        emit('EXIT', '1')
        return 1
    return follow(int(meta.get('pid') or 0), out_path, meta_path, meta, skip_log, skip_out)


def cancel(pid):
    if 'macbuild' not in sh(['ps', '-p', str(pid), '-o', 'command=']):
        emit('ERR', 'pid %d is not a MacBuild build' % pid)
        return 1
    os.kill(pid, signal.SIGINT)
    emit('CANCEL', str(pid))
    return 0


def main(argv):
    mode = argv[0] if argv else ''
    if mode == 'probe':
        emit('PROBE', json.dumps(probe(expand(argv[1]) if len(argv) > 1 else '')))
        return 0
    if mode == 'history' and len(argv) >= 3:
        history(argv[1], int(argv[2]))
        return 0
    if mode == 'run' and len(argv) >= 3:
        return run(expand(argv[1]), argv[2], argv[3:])
    if mode == 'attach' and len(argv) >= 4:
        return attach(argv[1], int(argv[2]), int(argv[3]), argv[4] if len(argv) > 4 else '')
    if mode == 'cancel' and len(argv) == 2:
        return cancel(int(argv[1]))
    emit('ERR', 'usage: probe | history PROJECT N | run MACBUILD PROJECT ARGS | attach ID SKIP_LOG SKIP_OUT [OUT] | cancel PID')
    return 2


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except (BrokenPipeError, KeyboardInterrupt):
        # The connection went away: MacBuild runs in its own session and goes on; `wsm build` attaches again.
        try:
            sys.stdout = None
        except Exception:
            pass
        os._exit(0)
)PY");
    return s;
}

}  // namespace wsm::runtime::macbuild
