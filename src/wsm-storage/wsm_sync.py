#!/usr/bin/env python3
"""Two-way source-file sync between two directory trees (design E in docs/native-storage.md).

Windows side = source of truth: on a conflict (both sides changed since the last sync) the
Windows copy wins and the Mac copy is kept as <name>.mac-conflict. Per-project ignore lists keep
build output and dependencies (node_modules, DerivedData, .build, ...) on the native Mac disk
only. Pure standard library; roots are plain paths, so the Mac side can be a mounted folder or
(for the real thing) run on the guest over ssh. Experimental, off by default: only runs when
invoked. Usage: wsm_sync.py WIN_ROOT MAC_ROOT [--dry-run] [--ignore-file .wsmignore]
"""
import fnmatch, hashlib, json, os, shutil, sys

DEFAULT_IGNORE = ["node_modules", ".build", "DerivedData", "build", "dist", "target", "Pods",
                  "*.xcuserstate", ".DS_Store", "Thumbs.db", ".wsm-sync.json", "*.mac-conflict", ".git/index.lock"]

def load_ignore(win_root, name=".wsmignore"):
    pats = list(DEFAULT_IGNORE)
    p = os.path.join(win_root, name)
    if os.path.exists(p):
        pats += [l.strip() for l in open(p, encoding="utf8") if l.strip() and not l.startswith("#")]
    return pats

def ignored(rel, pats):
    parts = rel.split("/")
    for pat in pats:
        if "/" in pat.strip("/"):
            if fnmatch.fnmatch(rel, pat.strip("/")): return True
        elif any(fnmatch.fnmatch(x, pat) for x in parts): return True
    return False

def scan(root, pats):
    out = {}
    for d, dirs, files in os.walk(root):
        rel_d = os.path.relpath(d, root).replace(os.sep, "/")
        dirs[:] = [x for x in dirs if not ignored(("" if rel_d == "." else rel_d + "/") + x, pats)]
        for f in files:
            rel = f if rel_d == "." else rel_d + "/" + f
            if ignored(rel, pats): continue
            full = os.path.join(d, f)
            try: st = os.stat(full)
            except OSError: continue
            out[rel] = (st.st_size, int(st.st_mtime_ns // 1000))   # size + mtime in microseconds
    return out

def digest(path):
    h = hashlib.blake2b(digest_size=16)
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""): h.update(b)
    return h.hexdigest()

def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + ".wsm-tmp"
    shutil.copy2(src, tmp); os.replace(tmp, dst)

def sync(win, mac, dry=False, pats=None, state_path=None):
    """Returns the list of (action, rel). State = content digest of each file at the last sync."""
    pats = pats if pats is not None else load_ignore(win)
    state_path = state_path or os.path.join(win, ".wsm-sync.json")
    try: base = json.load(open(state_path))
    except (OSError, ValueError): base = {}
    w, m, actions, new = scan(win, pats), scan(mac, pats), [], {}
    for rel in sorted(set(w) | set(m) | set(base)):
        wp, mp = os.path.join(win, rel), os.path.join(mac, rel)
        wd = digest(wp) if rel in w else None
        md = digest(mp) if rel in m else None
        b = base.get(rel)
        if wd == md:
            if wd: new[rel] = wd
            continue
        w_changed, m_changed = wd != b, md != b
        if w_changed and m_changed and wd and md:
            actions.append(("conflict: windows wins, mac copy kept as .mac-conflict", rel))
            if not dry: copy(mp, mp + ".mac-conflict"); copy(wp, mp)
            new[rel] = wd
        elif w_changed and wd is None and md is not None and not m_changed:
            actions.append(("delete on mac", rel))
            if not dry: os.remove(mp)
        elif m_changed and md is None and wd is not None and not w_changed:
            actions.append(("delete on windows", rel))
            if not dry: os.remove(wp)
        elif w_changed and wd is None and m_changed:       # deleted on windows, edited on mac: keep the edit
            actions.append(("restore to windows (edited on mac)", rel))
            if not dry: copy(mp, wp)
            new[rel] = md
        elif w_changed and wd:
            actions.append(("windows -> mac", rel))
            if not dry: copy(wp, mp)
            new[rel] = wd
        elif m_changed and md:
            actions.append(("mac -> windows", rel))
            if not dry: copy(mp, wp)
            new[rel] = md
    if not dry:
        with open(state_path, "w") as f: json.dump(new, f)
    return actions

if __name__ == "__main__":
    a = [x for x in sys.argv[1:] if not x.startswith("--")]
    if len(a) != 2: print(__doc__); sys.exit(2)
    for act, rel in sync(a[0], a[1], dry="--dry-run" in sys.argv): print(act, rel)
