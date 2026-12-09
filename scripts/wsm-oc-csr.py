#!/usr/bin/env python3
"""Host-side fallback for WSM's SIP switch: edits csr-active-config in OpenCore's config.plist,
either as a plain file or inside a raw copy of opencore.qcow2. Standard library only.

The primary route runs inside the guest (src/wsm-guest-agent/grants/wsm-sip.sh, which mounts the
OpenCore partition with diskutil). Use this one when the guest cannot boot or has no ssh:

    qemu-img convert -O raw opencore.qcow2 oc.raw              (VM stopped)
    python wsm-oc-csr.py --image oc.raw --get
    python wsm-oc-csr.py --image oc.raw --set 0x67             (or --set 0 to turn SIP fully on)
    qemu-img convert -O qcow2 oc.raw opencore.qcow2.new        then swap files, keep the old one

    python wsm-oc-csr.py --plist config.plist --set 0x67       a loose config.plist

Before writing, the original config.plist is saved next to the target (<image>.config.plist.orig, or
<plist>.orig); it is never overwritten, so --restore-orig always gets back the very first state.
Exit codes: 0 ok, 2 usage, 3 not found / not an OpenCore config, 4 write failed.
"""
import argparse
import os
import plistlib
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wsm_fat  # noqa: E402

GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
KEY = "csr-active-config"
CONFIG_PATH = "EFI/OC/config.plist"


def csr_bytes(value):
    if not 0 <= value <= 0xFFF:
        raise ValueError("value must be 0x0..0xfff")
    if value & 0x800:
        raise ValueError("refusing 0x800 (unauthenticated root): WSM never needs it")
    return value.to_bytes(4, "little")


def get_csr(cfg):
    v = cfg.get("NVRAM", {}).get("Add", {}).get(GUID, {}).get(KEY)
    return int.from_bytes(v, "little") if isinstance(v, (bytes, bytearray)) and len(v) == 4 else None


def set_csr(cfg_bytes, value):
    """Returns the new config.plist bytes (XML) with csr-active-config set and listed under Delete."""
    cfg = plistlib.loads(cfg_bytes)
    if not isinstance(cfg, dict) or "NVRAM" not in cfg:
        raise ValueError("not an OpenCore config.plist (no NVRAM section)")
    nv = cfg["NVRAM"]
    nv.setdefault("Add", {}).setdefault(GUID, {})[KEY] = csr_bytes(value)
    dl = nv.setdefault("Delete", {}).setdefault(GUID, [])
    if KEY not in dl:
        dl.append(KEY)
    return plistlib.dumps(cfg, fmt=plistlib.FMT_XML, sort_keys=False)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--image", help="raw disk image (qemu-img convert -O raw opencore.qcow2 ...)")
    src.add_argument("--plist", help="a config.plist file")
    act = ap.add_mutually_exclusive_group(required=True)
    act.add_argument("--get", action="store_true")
    act.add_argument("--set", help="new value, e.g. 0x67 or 0")
    act.add_argument("--restore-orig", action="store_true", help="put back the saved original config.plist")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    if a.plist:
        target = a.plist
        if not os.path.isfile(target):
            print("no such file: " + target, file=sys.stderr); return 3
        current = open(target, "rb").read()
        backup = target + ".orig"
        def write(blob):
            tmp = target + ".tmp"
            with open(tmp, "wb") as f:
                f.write(blob)
            os.replace(tmp, target)
        img = None
    else:
        backup = a.image + ".config.plist.orig"
        try:
            img = open(a.image, "rb" if (a.get or a.dry_run) else "r+b")
            vol = wsm_fat.find_file(img, CONFIG_PATH)
            current = vol.read(CONFIG_PATH)
        except (OSError, wsm_fat.FatError) as e:
            print("cannot read %s from %s: %s" % (CONFIG_PATH, a.image, e), file=sys.stderr); return 3
        def write(blob):
            vol.replace(CONFIG_PATH, blob)
            if vol.read(CONFIG_PATH) != blob:
                raise OSError("read-back mismatch")
    try:
        cfg = plistlib.loads(current)
    except Exception as e:  # noqa: BLE001
        print("config.plist does not parse: %s" % e, file=sys.stderr); return 3

    if a.get:
        v = get_csr(cfg)
        print("csr-active-config: " + ("not set" if v is None else "0x%x" % v))
        return 0
    if a.restore_orig:
        if not os.path.isfile(backup):
            print("no saved original at " + backup, file=sys.stderr); return 3
        new = open(backup, "rb").read()
    else:
        try:
            value = int(a.set, 0)
            new = set_csr(current, value)
        except ValueError as e:
            print(str(e), file=sys.stderr); return 2
    if a.dry_run:
        print("would write %d bytes (now %d); csr-active-config -> %s" % (
            len(new), len(current), "orig" if a.restore_orig else "0x%x" % value))
        return 0
    if not a.restore_orig and not os.path.exists(backup):
        with open(backup, "wb") as f:
            f.write(current)
    try:
        write(new)
    except (OSError, wsm_fat.FatError) as e:
        print("write failed: %s" % e, file=sys.stderr); return 4
    finally:
        if img:
            img.close()
    print("csr-active-config is now %s (takes effect at the next boot)" % (
        "the original value" if a.restore_orig else "0x%x" % value))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
