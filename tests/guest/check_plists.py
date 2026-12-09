#!/usr/bin/env python3
"""Validates every property list and JSON file the guest side ships (plutil is not on Linux).

    python3 -I tests/guest/check_plists.py <repo root>

Plists: parsed with plistlib; LaunchAgents/Daemons must have Label + ProgramArguments, and the
Label must match the file name. Info.plist files must have the bundle keys LaunchServices needs.
JSON: parsed with json. Exit 1 on the first class of problems found (all problems are printed).
"""
import glob
import json
import os
import plistlib
import sys


def main(root):
    problems = []
    plists = sorted(set(glob.glob(os.path.join(root, "src/wsm-guest-agent/**/*.plist"), recursive=True) +
                        glob.glob(os.path.join(root, "src/wsm-guest/**/*.plist"), recursive=True)))
    for p in plists:
        try:
            with open(p, "rb") as f:
                d = plistlib.load(f)
        except Exception as e:  # noqa: BLE001 - report any parse error
            problems.append(f"{p}: not a valid plist: {e}")
            continue
        name = os.path.basename(p)
        if name == "Info.plist":
            for k in ("CFBundleIdentifier", "CFBundleExecutable", "CFBundlePackageType", "CFBundleName"):
                if k not in d:
                    problems.append(f"{p}: missing {k}")
        elif name.startswith("com."):
            if d.get("Label") + ".plist" != name:
                problems.append(f"{p}: Label {d.get('Label')!r} does not match the file name")
            if not isinstance(d.get("ProgramArguments"), list) or not d["ProgramArguments"]:
                problems.append(f"{p}: ProgramArguments missing")
        print(f"plist ok: {os.path.relpath(p, root)}")
    jsons = sorted(glob.glob(os.path.join(root, "src/wsm-guest-agent/**/*.json"), recursive=True) +
                   glob.glob(os.path.join(root, "tests/fixtures/notifications/*.json")) +
                   glob.glob(os.path.join(root, "tests/fixtures/link_router/*.json")) +
                   glob.glob(os.path.join(root, "tests/fixtures/provision/*.json")))
    for p in jsons:
        try:
            with open(p, encoding="utf-8") as f:
                json.load(f)
            print(f"json ok: {os.path.relpath(p, root)}")
        except Exception as e:  # noqa: BLE001
            problems.append(f"{p}: invalid JSON: {e}")
    for msg in problems:
        print("PROBLEM:", msg)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "."))
