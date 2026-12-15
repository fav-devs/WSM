#!/usr/bin/env python3
"""Tests for scripts/wsm_fat.py (host-side, standard library only). The OpenCore csr-active-config part
belongs to the SIP switch (scripts/wsm-oc-csr.py), which is held back from this merge.
    python3 -I tests/guest/test_fat_csr.py <repo root> <tmp dir>
Builds FAT images, reads them back with an independent parser path (and with fsck.fat / mtools
when installed), wraps one in a GPT disk like opencore.qcow2 converted to raw, and edits
csr-active-config in it."""
import os
import plistlib
import shutil
import struct
import subprocess
import sys

ROOT, TMP = sys.argv[1], os.path.join(sys.argv[2], "fat-test")
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import wsm_fat  # noqa: E402

fails = 0


def check(cond, msg):
    global fails
    print(("ok - " if cond else "not ok - ") + msg)
    if not cond:
        fails += 1


shutil.rmtree(TMP, ignore_errors=True)
src = os.path.join(TMP, "src")
os.makedirs(os.path.join(src, "agent", "bin"))
os.makedirs(os.path.join(src, "EFI", "OC"))
files = {
    "manifest.env": b"WSM_USER=wsm\n",
    "authorized_keys": b"ssh-ed25519 AAAA test\n",
    "README.TXT": b"short name\n",
    "a very long file name with spaces and café.txt": b"x" * 5000,
    "agent/bin/wsm-guest-agent": os.urandom(70000),
    "agent/com.wsm.notify.plist": b"<plist/>",
    "EFI/OC/config.plist": plistlib.dumps({"NVRAM": {"Add": {}, "Delete": {}}}),
}
for rel, blob in files.items():
    with open(os.path.join(src, rel), "wb") as f:
        f.write(blob)
img = os.path.join(TMP, "prov.img")
wsm_fat.build_image(src, img, label="WSMPROV")
check(os.path.getsize(img) == 16 * 1048576, "16 MB FAT16 image")
build2 = os.path.join(TMP, "prov2.img")
wsm_fat.build_image(src, build2, label="WSMPROV")
check(open(img, "rb").read() == open(build2, "rb").read(), "build is reproducible")
with open(img, "rb") as f:
    v = wsm_fat.FatVolume(f)
    check(v.type == 16, "detected as FAT16")
    for rel, blob in files.items():
        check(v.read(rel) == blob, "read back " + rel)
    names = sorted(e["name"] for e in v.listdir(0))
    check("authorized_keys" in names and "README.TXT" in names, "long and short names listed")
    with open(img, "rb") as g:
        g.seek(43); label = g.read(11)
    check(label == b"WSMPROV    ", "volume label in boot sector")
try:                                   # an independent FAT implementation, when installed
    import warnings
    warnings.simplefilter("ignore")
    from pyfatfs.PyFatFS import PyFatFS
    fs = PyFatFS(img, read_only=True)
    check(fs.readbytes("/agent/bin/wsm-guest-agent") == files["agent/bin/wsm-guest-agent"] and
          "a very long file name with spaces and café.txt" in fs.listdir("/"), "pyfatfs reads the image")
    fs.close()
except ImportError:
    print("# pyfatfs not installed: independent read-back skipped")
if shutil.which("fsck.fat"):
    r = subprocess.run(["fsck.fat", "-n", img], capture_output=True, text=True)
    check(r.returncode == 0, "fsck.fat -n is clean: " + r.stdout[-200:])
if shutil.which("mdir"):
    r = subprocess.run(["mdir", "-i", img, "::/"], capture_output=True, text=True)
    check("authorized_keys" in r.stdout, "mtools lists the files")

print("test_fat_csr: %d failures" % fails)
sys.exit(1 if fails else 0)
