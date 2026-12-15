#!/usr/bin/env python3
"""Tests for scripts/build-provision-image.py and the Setup Assistant key lists.
    python3 -I tests/guest/test_provision_image.py <repo root> <tmp dir>"""
import hashlib
import importlib.util
import os
import plistlib
import re
import shutil
import subprocess
import sys

ROOT, TMP = sys.argv[1], os.path.join(sys.argv[2], "provision-test")
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import wsm_fat  # noqa: E402

spec = importlib.util.spec_from_file_location("bpi", os.path.join(ROOT, "scripts", "build-provision-image.py"))
bpi = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bpi)

fails = 0


def check(cond, msg):
    global fails
    print(("ok - " if cond else "not ok - ") + msg)
    if not cond:
        fails += 1


shutil.rmtree(TMP, ignore_errors=True)
os.makedirs(TMP)

# ShadowHashData: the documented macOS layout and a hash that verifies.
p = bpi.shadow_hash_plist("pässword", 20000, salt=b"\x01" * 32)
d = plistlib.loads(p)["SALTED-SHA512-PBKDF2"]
check(sorted(d) == ["entropy", "iterations", "salt"], "ShadowHashData keys")
check(len(d["entropy"]) == 128 and len(d["salt"]) == 32 and d["iterations"] == 20000, "entropy 128 bytes, salt 32 bytes")
check(d["entropy"] == hashlib.pbkdf2_hmac("sha512", "pässword".encode(), b"\x01" * 32, 20000, 128), "PBKDF2-SHA512 of the UTF-8 password")
check(bpi.verify_shadow_hash(p, "pässword") and not bpi.verify_shadow_hash(p, "password"), "verify accepts only the right password")
check(plistlib.loads(bpi.shadow_hash_plist("x", 10000))["SALTED-SHA512-PBKDF2"]["salt"] !=
      plistlib.loads(bpi.shadow_hash_plist("x", 10000))["SALTED-SHA512-PBKDF2"]["salt"], "random salt per build")

# kcpassword: vector worked out by hand from Apple's key (independent of the loop in the code).
check(bpi.kcpassword("password").hex() == "0de82150a5d3af8ea3b91f7d", "kcpassword('password') vector")
check(len(bpi.kcpassword("a" * 11)) == 12 and len(bpi.kcpassword("a" * 12)) == 24, "kcpassword padded to 12 with a NUL")

# Builder end to end: stage dir + FAT image.
pwf = os.path.join(TMP, "pw")
with open(pwf, "w") as f:
    f.write("s3cret pass\r\n")
key = os.path.join(TMP, "key.pub")
with open(key, "w") as f:
    f.write("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAItest wsm\n")
stage, img = os.path.join(TMP, "stage"), os.path.join(TMP, "prov.img")
rc = bpi.main(["--stage-dir", stage, "--image", img, "--password-file", pwf, "--authorized-keys", key,
               "--iterations", "10000", "--language", "fr-CH", "--locale", "fr_CH", "--timezone", "Europe/Zurich",
               "--keyboard", "com.apple.keylayout.SwissFrench:Swiss French"])
check(rc == 0, "builder succeeds")
with open(os.path.join(stage, "wsm-provision.conf")) as f:
    conf = f.read()
kv = dict(line.split("=", 1) for line in conf.splitlines() if line and not line.startswith("#"))
check(kv.get("user_name") == "wsm" and kv.get("user_uid") == "501" and kv.get("version") == "1", "manifest basics")
check(kv.get("autologin") == "no" and kv.get("sudo_nopasswd") == "no", "opt-ins off by default")
check(kv.get("memory_adaptive") == "yes" and "memory_limit_mib" not in kv, "adaptive memory on by default, no limit")
check(kv.get("keyboard_layout_name") == "Swiss French" and kv.get("remote_login") == "yes", "keyboard + remote login")
with open(os.path.join(stage, "shadowhash.plist"), "rb") as f:
    check(bpi.verify_shadow_hash(f.read(), "s3cret pass"), "password read without its line ending")
everything = b"".join(open(os.path.join(dp, fn), "rb").read() for dp, _, fns in os.walk(stage) for fn in fns)
check(b"s3cret" not in everything, "plain password nowhere in the payload")
check(not os.path.exists(os.path.join(stage, "kcpassword")), "no kcpassword without --autologin")
with open(img, "rb") as f:
    v = wsm_fat.FatVolume(f)
    names = {e["name"] for e in v.listdir(0)}
    check({"wsm-provision.conf", "wsm-firstboot.sh", "wsm-stage-firstboot.sh", "com.wsm.firstboot.plist",
           "shadowhash.plist", "authorized_keys"} <= names, "FAT image holds the payload (long names)")
    check(v.read("wsm-firstboot.sh") == open(os.path.join(ROOT, "src/wsm-guest/firstboot/wsm-firstboot.sh"), "rb").read(),
          "FAT copy of wsm-firstboot.sh is exact")
    f.seek(43)
    check(f.read(11).rstrip() == b"WSMPROV", "volume label WSMPROV")
try:
    import pyfatfs.PyFat  # noqa: F401  (optional independent reader)
    from fs import open_fs  # noqa: F401
    from pyfatfs.PyFatFS import PyFatFS
    fs = PyFatFS(img, read_only=True)
    check(fs.readbytes("/wsm-provision.conf").decode() == conf, "pyfatfs reads the same manifest")
    fs.close()
except ImportError:
    print("ok - pyfatfs not installed: cross-check skipped")

# Refusals.
def refused(args, what):
    out = os.path.join(TMP, "r")
    shutil.rmtree(out, ignore_errors=True)
    check(bpi.main(["--stage-dir", out, "--password-file", pwf, "--iterations", "10000"] + args) != 0, what)

refused(["--user", "root"], "reserved user refused")
refused(["--user", "Bad Name"], "invalid user refused")
refused(["--uid", "500"], "uid below 501 refused")
refused(["--timezone", "Europe/../etc"], "path-like time zone refused")
refused(["--keyboard", "us"], "keyboard without com.apple.keylayout refused")
refused(["--full-name", 'a"b'], "quote in full name refused")
refused(["--authorized-keys", pwf], "non-key authorized_keys refused")
check(subprocess.run([sys.executable, "-I", os.path.join(ROOT, "scripts/build-provision-image.py"), "--stage-dir",
                      os.path.join(TMP, "x"), "--password-file", pwf, "--iterations", "100"],
                     capture_output=True).returncode != 0, "weak iteration count refused")
refused(["--autologin"] + ["--computer-name", "x" * 70], "overlong computer name refused")
refused(["--memory-limit-mib", "1024"], "adaptive memory limit below 2 GB refused")
os.makedirs(os.path.join(TMP, "notempty"), exist_ok=True)
open(os.path.join(TMP, "notempty", "f"), "w").close()
check(bpi.main(["--stage-dir", os.path.join(TMP, "notempty"), "--password-file", pwf]) != 0, "non-empty stage dir refused")
# --autologin writes kcpassword that matches the password
ad = os.path.join(TMP, "auto")
check(bpi.main(["--stage-dir", ad, "--password-file", pwf, "--iterations", "10000", "--autologin"]) == 0, "autologin build")
check(open(os.path.join(ad, "kcpassword"), "rb").read() == bpi.kcpassword("s3cret pass"), "kcpassword file")

# Setup Assistant keys: wsm-firstboot.sh must write what wsm-offline-setup.sh writes.
def words_after(text, pattern):
    m = re.search(pattern, text, re.S)
    return set(m.group(1).replace("\\\n", " ").split()) if m else set()

off = open(os.path.join(ROOT, "src/wsm-guest/provision/wsm-offline-setup.sh")).read()
fb = open(os.path.join(ROOT, "src/wsm-guest/firstboot/wsm-firstboot.sh")).read()
off_didsee = words_after(off, r"for k in (DidSee.*?); do")
fb_didsee = words_after(fb, r'DIDSEE_KEYS="(.*?)"')
off_skip = words_after(off, r'SKIP="(.*?)"')
fb_skip = words_after(fb, r'SKIP_ITEMS="(.*?)"')
check(len(off_didsee) > 20 and off_didsee == fb_didsee, f"DidSee keys in sync ({sorted(off_didsee ^ fb_didsee)})")
check(len(off_skip) > 20 and off_skip == fb_skip, f"SkipSetupItems in sync ({sorted(off_skip ^ fb_skip)})")

print(f"test_provision_image: {fails} failures")
sys.exit(1 if fails else 0)
