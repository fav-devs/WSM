#!/usr/bin/env python3
"""scripts/build-guest-bundle.py is deterministic and its manifest is what wsmg expects.

    python3 -I tests/guest/test_guest_bundle.py <repo root> <tmp dir>

- building twice gives the same zip bytes and the same index;
- a checkout with CRLF line endings (a Windows checkout) gives the same content_id;
- content_id and every sha256/size in guest-manifest.json are recomputed here;
- zip entries are sorted, under one top directory, dated 1980-01-01, with the manifest's modes;
- every legacy name has a shim, and each shim runs wsmg;
- the index names the zip, its size and its sha256.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile

ROOT, TMP = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
BUILDER = os.path.join(ROOT, "scripts", "build-guest-bundle.py")
fails = 0


def check(cond, what):
    global fails
    print(("ok - " if cond else "not ok - ") + what)
    if not cond:
        fails += 1


def build(root, out, *extra):
    r = subprocess.run([sys.executable, "-I", BUILDER, "--root", root, "--out", out, *extra],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr)
        raise SystemExit("builder failed")
    with open(os.path.join(out, "wsm-guest.json")) as f:
        return json.load(f)


base = os.path.join(TMP, "bundle-test")
shutil.rmtree(base, ignore_errors=True)
a, b = os.path.join(base, "a"), os.path.join(base, "b")
ia, ib = build(ROOT, a), build(ROOT, b)
za, zb = (open(os.path.join(d, i["zip"]), "rb").read() for d, i in ((a, ia), (b, ib)))
check(ia == ib, "same index twice")
check(za == zb, "same zip bytes twice")
check(ia["zip_sha256"] == hashlib.sha256(za).hexdigest() and ia["zip_size"] == len(za), "index names the zip's sha256 and size")
check(ia["zip"] == "wsm-guest-%s.zip" % ia["version"], "zip name")
with open(os.path.join(ROOT, "src/wsm-guest/wsmg/VERSION")) as f:
    check(ia["version"] == f.read().strip(), "version from src/wsm-guest/wsmg/VERSION")

z = zipfile.ZipFile(os.path.join(a, ia["zip"]))
names = z.namelist()
top = "wsm-guest-%s/" % ia["version"]
check(names == sorted(names), "zip entries sorted")
check(all(n.startswith(top) for n in names), "one top directory")
check(all(i.date_time == (1980, 1, 1, 0, 0, 0) for i in z.infolist()), "fixed timestamps")
mtext = z.read(top + "guest-manifest.json").decode()
m = json.loads(mtext)
files = m["files"]
check(m["schema"] == 1 and m["name"] == "wsm-guest" and m["content_id"] == ia["content_id"], "manifest header")
check([f["path"] for f in files] == sorted(f["path"] for f in files), "manifest sorted")
ok = True
for f in files:
    data = z.read(top + f["path"])
    mode = (z.getinfo(top + f["path"]).external_attr >> 16) & 0o777
    if hashlib.sha256(data).hexdigest() != f["sha256"] or len(data) != f["size"] or "%o" % mode != f["mode"]:
        ok = False
        print("  mismatch:", f["path"])
check(ok, "every file's sha256, size and mode match the manifest")
check(set(names) == {top + f["path"] for f in files} | {top + "guest-manifest.json"}, "zip holds exactly the manifest's files")
cid = hashlib.sha256("".join("%s %s %s\n" % (f["sha256"], f["mode"], f["path"]) for f in files).encode()).hexdigest()
check(cid == m["content_id"], "content_id recomputed")
# wsmg reads the manifest with sed: one entry per line, exactly this shape.
line_re = re.compile(r'^    \{"path": "[A-Za-z0-9._/+-]*", "mode": "[0-7]{3}", "size": [0-9]+, "sha256": "[0-9a-f]{64}"\},?$')
entry_lines = [l for l in mtext.split("\n") if l.startswith("    {")]
check(len(entry_lines) == len(files) and all(line_re.match(l) for l in entry_lines), "manifest layout wsmg can parse")
check(not any(b"\r\n" in z.read(top + f["path"]) for f in files if not f["path"].startswith("bin/")), "no CRLF in the payload")

shims = [f["path"] for f in files if f["path"].startswith("shims/")]
for legacy in ("wsm-trim.sh", "wsm-desktop.sh", "wsm-grants.sh", "wsm-firstboot.sh", "install-notify.sh",
               "install-link-router.sh", "wsm-agent", "wsm-guest-agent", "wsm_winshot", "wsm_apps", "wsm_netwatch", "wsm_notify"):
    check("shims/" + legacy in shims, "shim for " + legacy)
check(all(b'"$d/wsmg"' in z.read(top + s) for s in shims), "every shim runs wsmg")
# one executable holds the compiled modules: its dispatcher and every mode's source are in the payload
paths = [f["path"] for f in files]
for src in ("src/wsm-guest-agent/wsm_agent_main.m", "src/wsm-guest-agent/wsm_winshot.m", "src/wsm-guest-agent/wsm_apps.m",
            "src/wsm-guest-agent/wsm_netwatch.m", "src/wsm-guest-agent/wsm_guest_agent.m", "src/wsm-guest-agent/notify/wsm_notify.m",
            "src/wsm-guest-agent/window/wsm_winbus_mac.c"):
    check(src in paths, "payload has " + src)
check(b"wsmg\" agent " in z.read(top + "shims/wsm-agent"), "shims/wsm-agent runs `wsmg agent`")
gconf = z.read(top + "src/wsm-guest-agent/grants/grants.conf").decode()
gclients = {l.split("|")[3].strip() for l in gconf.splitlines() if l.strip() and not l.lstrip().startswith("#")}
check(gclients == {"/Users/wsm/bin/wsm-agent"}, "grants.conf: one client, wsm-agent")
check(all(f["mode"] == "755" for f in files if f["path"].startswith("shims/") or f["path"].endswith(".sh") or f["path"] == "wsmg"),
      "scripts are executable")

# A Windows checkout (CRLF everywhere) gives the same content.
crlf = os.path.join(base, "crlf-root")
for rel in ("src/wsm-guest", "src/wsm-guest-agent", "packaging/qemu/virtio-fs-wsm/real-mac",
            "src/wsm-runtime/include/wsm/bus"):   # every SOURCES root
    shutil.copytree(os.path.join(ROOT, rel), os.path.join(crlf, rel),
                    ignore=shutil.ignore_patterns("build", "*.o"))
shutil.copy(os.path.join(ROOT, "packaging/qemu/virtio-fs-wsm/inject-kext.sh"),
            os.path.join(crlf, "packaging/qemu/virtio-fs-wsm/inject-kext.sh"))   # the one file taken from that folder
os.makedirs(os.path.join(crlf, "packaging/qemu/wsm-bt"))
for fn in ("bt-diag.sh", "oc-bluetooth.sh"):   # the two taken from wsm-bt
    shutil.copy(os.path.join(ROOT, "packaging/qemu/wsm-bt", fn), os.path.join(crlf, "packaging/qemu/wsm-bt", fn))
n = 0
for dp, _, fns in os.walk(crlf):
    for fn in fns:
        p = os.path.join(dp, fn)
        if fn.endswith((".sh", ".c", ".h", ".m", ".plist", ".json", ".conf")) or fn in ("wsmg", "VERSION", "MIN_HOST_VERSION", "Makefile"):
            with open(p, "rb") as f:
                d = f.read()
            with open(p, "wb") as f:
                f.write(d.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
            os.chmod(p, 0o644)   # modes come from rules, not from the checkout
            n += 1
ic = build(crlf, os.path.join(base, "c"))
check(n > 50 and ic["content_id"] == ia["content_id"], "CRLF checkout, other modes: same content_id (%d files rewritten)" % n)

# A changed source changes the content_id.
with open(os.path.join(crlf, "src/wsm-guest-agent/common/wsm_b64.c"), "ab") as f:
    f.write(b"/* changed */\r\n")
check(build(crlf, os.path.join(base, "d"))["content_id"] != ia["content_id"], "a changed file changes content_id")

print("test_guest_bundle: %d failure(s)" % fails)
sys.exit(1 if fails else 0)
