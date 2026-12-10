#!/usr/bin/env python3
"""Two-way source sync between a Windows folder and a NATIVE copy on the Mac's own APFS disk
(design E, docs/native-storage.md). The Mac works on its local copy at local-disk speed (git, Xcode,
node); this keeps the two copies equal. Windows is the source of truth: when both sides changed the
same file since the last sync, the Windows copy wins and the Mac version is kept as NAME.mac-conflict.

  wsm_sync.py WIN_DIR MAC_DIR                 # MAC_DIR is local, or  host:path  (ssh alias, path relative to ~)
  wsm_sync.py WIN_DIR wsm:dev/proj --watch 2  # repeat every 2 s
  options: --dry-run  --once  --oneway PATTERN (repeatable; Windows->Mac only, Mac edits are reverted)

Defaults: .git is one-way (mirrored to the Mac so `git status` is native there; commit on Windows).
Per-project ignore list: WIN_DIR/.wsmignore (one pattern per line). Build output and dependencies
(node_modules, DerivedData, .build, build, dist, target, Pods ...) never sync: they live on each side only.

Change detection uses size + mtime (no hashing); copies move as tar streams, so one ssh round trip
carries a whole batch. Standard library only. Experimental: runs only when invoked.
"""
import fnmatch, io, json, os, shutil, subprocess, sys, tarfile, time

DEFAULT_IGNORE = ["node_modules", ".build", "DerivedData", "build", "dist", "target", "Pods", "*.xcuserstate",
                  ".DS_Store", "Thumbs.db", ".wsm-sync.json", "*.mac-conflict", "*.wsm-tmp", ".git/index.lock"]
DEFAULT_ONEWAY = [".git", ".git/*"]


def load_ignore(win_root, name=".wsmignore"):
    pats = list(DEFAULT_IGNORE)
    p = os.path.join(win_root, name)
    if os.path.exists(p):
        with open(p, encoding="utf8") as f:
            pats += [l.strip() for l in f if l.strip() and not l.startswith("#")]
    return pats


def ignored(rel, pats):
    parts = rel.split("/")
    for pat in pats:
        if "/" in pat.strip("/"):
            if fnmatch.fnmatch(rel, pat.strip("/")): return True
        elif any(fnmatch.fnmatch(x, pat) for x in parts): return True
    return False


def scan_dir(root, pats):
    """rel -> [size, mtime in microseconds]"""
    out = {}
    for d, dirs, files in os.walk(root):
        rel_d = os.path.relpath(d, root).replace(os.sep, "/")
        dirs[:] = [x for x in dirs if not ignored(("" if rel_d == "." else rel_d + "/") + x, pats)]
        for f in files:
            rel = f if rel_d == "." else rel_d + "/" + f
            if ignored(rel, pats): continue
            try: st = os.stat(os.path.join(d, f))
            except OSError: continue
            out[rel] = [st.st_size, st.st_mtime_ns // 1000]
    return out


def stat_files(root, rels):
    out = {}
    for rel in rels:
        try:
            st = os.stat(os.path.join(root, rel)); out[rel] = [st.st_size, st.st_mtime_ns // 1000]
        except OSError: out[rel] = None
    return out


def make_tar(root, rels):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as t:
        for rel in rels:
            try: t.add(os.path.join(root, rel), arcname=rel, recursive=False)
            except OSError: pass
    return buf.getvalue()


def extract_tar(root, data):
    with tarfile.open(fileobj=io.BytesIO(data), mode="r") as t:
        for m in t:
            if not m.isfile(): continue
            dst = os.path.join(root, *m.name.split("/"))
            if os.path.commonpath([os.path.abspath(root), os.path.abspath(dst)]) != os.path.abspath(root): continue   # no path escapes
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            tmp = dst + ".wsm-tmp"
            with t.extractfile(m) as src, open(tmp, "wb") as out: shutil.copyfileobj(src, out)
            os.utime(tmp, ns=(int(m.mtime * 1e9), int(m.mtime * 1e9)))
            os.replace(tmp, dst)


def remove_files(root, rels):
    for rel in rels:
        try: os.remove(os.path.join(root, rel))
        except OSError: pass


class LocalSide:
    def __init__(self, root): self.root = root; os.makedirs(root, exist_ok=True)
    def scan(self, pats): return scan_dir(self.root, pats)
    def stat(self, rels): return stat_files(self.root, rels)
    def fetch(self, rels): return make_tar(self.root, rels)
    def store(self, data): extract_tar(self.root, data)
    def remove(self, rels): remove_files(self.root, rels)
    def rename(self, rel, new): os.replace(os.path.join(self.root, rel), os.path.join(self.root, new))


# The remote half runs on the Mac: this module's own source is piped to `python3 -` over ssh.
class SshSide:
    def __init__(self, host, root, ssh=("ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"), python="python3"):
        self.host, self.root, self.ssh, self.python = host, root, list(ssh), python
        self.call("mkdir")

    def call(self, op, args=None, data=b""):
        payload = json.dumps({"root": self.root, "op": op, "args": args or {}}).encode()
        src = open(__file__, "rb").read()
        header = (len(payload)).to_bytes(8, "big") + payload
        # the script is passed with -c, stdin carries the request (and tar bytes)
        remote = "python3 -c " + shlex_quote("import sys\nexec(compile(sys.stdin.buffer.read(%d), 'wsm_sync', 'exec'))\nremote_main()" % len(src))
        p = subprocess.run(self.ssh + [self.host, remote], input=src + header + data, capture_output=True)
        if p.returncode != 0: raise RuntimeError("ssh %s failed: %s" % (self.host, p.stderr.decode(errors="replace")[:400]))
        return p.stdout

    def scan(self, pats): return json.loads(self.call("scan", {"pats": pats}))
    def stat(self, rels): return json.loads(self.call("stat", {"rels": rels}))
    def fetch(self, rels): return self.call("fetch", {"rels": rels})
    def store(self, data): self.call("store", data=data)
    def remove(self, rels): self.call("remove", {"rels": rels})
    def rename(self, rel, new): self.call("rename", {"rel": rel, "new": new})


def shlex_quote(s): return "'" + s.replace("'", "'\"'\"'") + "'"


def remote_main():
    """Runs on the Mac. stdin: 8-byte length, JSON request, then optional tar bytes."""
    stdin = sys.stdin.buffer
    n = int.from_bytes(stdin.read(8), "big"); req = json.loads(stdin.read(n))
    root = os.path.expanduser(req["root"]); a = req["args"]; op = req["op"]
    out = sys.stdout.buffer
    if op == "mkdir": os.makedirs(root, exist_ok=True)
    elif op == "scan": out.write(json.dumps(scan_dir(root, a["pats"])).encode())
    elif op == "stat": out.write(json.dumps(stat_files(root, a["rels"])).encode())
    elif op == "fetch": out.write(make_tar(root, a["rels"]))
    elif op == "store": extract_tar(root, stdin.read())
    elif op == "remove": remove_files(root, a["rels"])
    elif op == "rename": os.replace(os.path.join(root, a["rel"]), os.path.join(root, a["new"]))
    out.flush()


def sync(win, mac, dry=False, pats=None, oneway=None, state_path=None, batch_bytes=48 << 20):
    """One pass. win, mac: Side objects. Returns the list of (action, rel)."""
    pats = pats if pats is not None else load_ignore(win.root)
    oneway = DEFAULT_ONEWAY if oneway is None else oneway
    state_path = state_path or os.path.join(win.root, ".wsm-sync.json")
    try:
        with open(state_path) as f: base = json.load(f)
    except (OSError, ValueError): base = {}
    ws, ms = win.scan(pats), mac.scan(pats)
    actions, to_mac, to_win, del_mac, del_win, conflicts, new_base = [], [], [], [], [], [], {}
    for rel in sorted(set(ws) | set(ms) | set(base)):
        w, m = ws.get(rel), ms.get(rel)
        b = base.get(rel) or [None, None]
        wc, mc = w != b[0], m != b[1]
        if not wc and not mc:
            if rel in base: new_base[rel] = base[rel]
            continue
        one = ignored(rel, oneway) if oneway else False
        if wc and not mc:      # Windows changed (or deleted)
            if w is None: del_mac.append(rel); actions.append(("delete on mac", rel))
            else: to_mac.append(rel); actions.append(("windows -> mac", rel))
        elif mc and not wc:    # only the Mac changed
            if one:
                if w is None: del_mac.append(rel); actions.append(("revert (one-way): delete on mac", rel))
                else: to_mac.append(rel); actions.append(("revert (one-way): windows -> mac", rel))
            elif m is None: del_win.append(rel); actions.append(("delete on windows", rel))
            else: to_win.append(rel); actions.append(("mac -> windows", rel))
        else:                  # both changed
            if w is not None and m is not None:
                conflicts.append(rel); to_mac.append(rel); actions.append(("conflict: windows wins, mac copy kept as .mac-conflict", rel))
            elif w is None and m is not None:
                if one: del_mac.append(rel); actions.append(("delete on mac (one-way)", rel))
                else: to_win.append(rel); actions.append(("restore to windows (edited on mac)", rel))
            elif m is None and w is not None: to_mac.append(rel); actions.append(("restore to mac (windows wins)", rel))
            else: pass         # both deleted
    if dry: return actions
    for rel in conflicts: mac.rename(rel, rel + ".mac-conflict")
    def push(src, dst, rels):
        chunk, size = [], 0
        for rel in rels:
            chunk.append(rel); size += (ws.get(rel) or ms.get(rel) or [0])[0]
            if size >= batch_bytes: dst.store(src.fetch(chunk)); chunk, size = [], 0
        if chunk: dst.store(src.fetch(chunk))
    push(win, mac, to_mac); push(mac, win, to_win)
    if del_mac: mac.remove(del_mac)
    if del_win: win.remove(del_win)
    touched = sorted(set(to_mac) | set(to_win) | set(del_mac) | set(del_win))
    wst, mst = (win.stat(touched), mac.stat(touched)) if touched else ({}, {})
    for rel in set(ws) | set(ms):
        if rel in touched: continue
        if rel in ws or rel in ms: new_base[rel] = [ws.get(rel), ms.get(rel)]
    for rel in touched:
        if wst.get(rel) or mst.get(rel): new_base[rel] = [wst.get(rel), mst.get(rel)]
    with open(state_path, "w") as f: json.dump(new_base, f)
    return actions


def parse_side(spec):
    if ":" in spec and not (len(spec) > 1 and spec[1] == ":" and spec[2:3] in ("\\", "/")):   # not a drive letter
        host, path = spec.split(":", 1); return SshSide(host, path)
    return LocalSide(spec)


if __name__ == "__main__":
    args = [a for a in sys.argv[1:]]
    flags = {"--dry-run", "--once"}
    watch, oneway, pos, i = 0.0, [], [], 0
    while i < len(args):
        a = args[i]
        if a == "--watch": watch = float(args[i + 1]); i += 1
        elif a == "--oneway": oneway.append(args[i + 1]); i += 1
        elif a not in flags: pos.append(a)
        i += 1
    if len(pos) != 2: print(__doc__); sys.exit(2)
    win, mac = LocalSide(pos[0]), parse_side(pos[1])
    while True:
        t0 = time.time()
        acts = sync(win, mac, dry="--dry-run" in args, oneway=(DEFAULT_ONEWAY + oneway))
        for act, rel in acts: print(act, rel)
        if acts: print("(%d changes, %.2f s)" % (len(acts), time.time() - t0), flush=True)
        if not watch or "--once" in args: break
        time.sleep(watch)
