#!/usr/bin/env python3
"""Tests for scripts/wsm_fat.py and scripts/wsm-oc-csr.py (host-side, standard library only).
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

# A GPT disk with the FAT volume as its first partition at LBA 2048 (like OpenCore's disk).
disk = os.path.join(TMP, "oc.raw")
part = open(img, "rb").read()
with open(disk, "wb") as d:
    d.truncate(2048 * 512 + len(part) + 34 * 512)
    hdr = bytearray(92)
    hdr[0:8] = b"EFI PART"
    struct.pack_into("<IIIIQQQQ16sQIII", hdr, 8, 0x10000, 92, 0, 0, 1, 0, 34, 0, b"\0" * 16, 2, 128, 128, 0)
    entry = bytearray(128)
    entry[0:16] = bytes.fromhex("28732AC11FF8D211BA4B00A0C93EC93B")    # EFI System Partition
    struct.pack_into("<QQ", entry, 32, 2048, 2048 + len(part) // 512 - 1)
    d.seek(512); d.write(hdr)
    d.seek(1024); d.write(entry)
    d.seek(2048 * 512); d.write(part)

tool = os.path.join(ROOT, "scripts", "wsm-oc-csr.py")
run = lambda *a: subprocess.run([sys.executable, "-I", tool] + list(a), capture_output=True, text=True)
r = run("--image", disk, "--get")
check(r.returncode == 0 and "not set" in r.stdout, "get on a config without the value")
r = run("--image", disk, "--set", "0x67", "--dry-run")
check(r.returncode == 0 and "would write" in r.stdout, "dry run")
r = run("--image", disk, "--set", "0x67")
check(r.returncode == 0, "set 0x67: " + r.stderr)
r = run("--image", disk, "--get")
check("0x67" in r.stdout, "reads back 0x67")
with open(disk, "rb") as d:
    v = wsm_fat.find_file(d, "EFI/OC/config.plist")
    cfg = plistlib.loads(v.read("EFI/OC/config.plist"))
    check(cfg["NVRAM"]["Delete"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"] == ["csr-active-config"], "listed under Delete")
    check(v.read("agent/bin/wsm-guest-agent") == files["agent/bin/wsm-guest-agent"], "other files untouched")
check(os.path.isfile(disk + ".config.plist.orig"), "original saved")
r = run("--image", disk, "--set", "0x800")
check(r.returncode == 2, "0x800 refused")
# Grow the file past one cluster: the chain is extended, then shrunk again.
with open(disk, "r+b") as d:
    v = wsm_fat.find_file(d, "EFI/OC/config.plist")
    big = plistlib.dumps({"NVRAM": {"Add": {}, "Delete": {}}, "Pad": "y" * 20000})
    v.replace("EFI/OC/config.plist", big)
    check(v.read("EFI/OC/config.plist") == big, "file grown across clusters")
    v.replace("EFI/OC/config.plist", files["EFI/OC/config.plist"])
    check(v.read("EFI/OC/config.plist") == files["EFI/OC/config.plist"], "file shrunk again")
    check(v.read("manifest.env") == files["manifest.env"], "neighbours intact after resize")
r = run("--image", disk, "--restore-orig")
check(r.returncode == 0, "restore original")
with open(disk, "rb") as d:
    check(wsm_fat.find_file(d, "EFI/OC/config.plist").read("EFI/OC/config.plist") == files["EFI/OC/config.plist"], "original bytes back")
# Loose plist mode.
pl = os.path.join(TMP, "config.plist")
open(pl, "wb").write(files["EFI/OC/config.plist"])
r = subprocess.run([sys.executable, "-I", tool, "--plist", pl, "--set", "2"], capture_output=True, text=True)
check(r.returncode == 0 and plistlib.load(open(pl, "rb"))["NVRAM"]["Add"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"]["csr-active-config"] == b"\2\0\0\0", "plist mode")
r = subprocess.run([sys.executable, "-I", tool, "--plist", os.path.join(TMP, "none.plist"), "--get"], capture_output=True, text=True)
check(r.returncode == 3, "missing plist")
# Corrupt images are refused, not written.
bad = os.path.join(TMP, "bad.raw")
open(bad, "wb").write(os.urandom(4 * 1048576))
r = run("--image", bad, "--set", "0x67")
check(r.returncode == 3, "random bytes refused")
print("test_fat_csr: %d failures" % fails)
sys.exit(1 if fails else 0)
