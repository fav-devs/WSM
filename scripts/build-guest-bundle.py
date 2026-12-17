#!/usr/bin/env python3
"""Builds the single WSM guest payload: wsm-guest-<version>.zip + its index (docs/guest-bundle.md).

    python3 scripts/build-guest-bundle.py [--out DIR] [--version V] [--min-host V] [--prebuilt DIR]
                                          [--root REPO] [--stage DIR]

Output in --out (default dist/guest):
    wsm-guest-<version>.zip    one top directory wsm-guest-<version>/ holding wsmg, guest-manifest.json,
                               shims/, src/... (the guest sources and scripts, at their repository paths)
                               and, with --prebuilt, bin/ (helpers compiled on a Mac; a space in a
                               top-level name, "WSM Companion.app", is stored as "+")
    wsm-guest.json             the index the Windows host reads without opening the zip:
                               {"version","content_id","min_host_version","zip","zip_sha256","zip_size"}
--stage DIR also writes the payload unpacked into DIR (tests, `wsmg install --from DIR`).

Deterministic: files sorted, fixed timestamps (1980-01-01), modes from rules (not from the checkout, so a
Windows checkout gives the same result), text files normalised to LF. The same sources give the same
content_id everywhere; the zip bytes are also identical where the same zlib version compresses them.

guest-manifest.json has a fixed layout (one file entry per line) because wsmg reads it with sed:
    {
      "schema": 1,
      "name": "wsm-guest",
      "version": "0.3.0",
      "min_host_version": "0.2.6",
      "min_macos": "26.0",
      "content_id": "<sha256>",
      "files": [
        {"path": "shims/wsm-trim.sh", "mode": "755", "size": 123, "sha256": "<hex>"},
        ...
      ]
    }
content_id = sha256 of the lines "<sha256> <mode> <path>\\n" for every file, sorted by path (byte order).
"""
import argparse
import hashlib
import json
import os
import re
import sys
import zipfile

VERSION_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?$")
PATH_RE = re.compile(r"^[A-Za-z0-9._/+-]+$")
ZIP_TIME = (1980, 1, 1, 0, 0, 0)
MIN_MACOS = "26.0"

# Repository files carried by the payload (directories: their files, not recursive unless listed).
SOURCES = [
    ("src/wsm-guest/agent", r".*\.sh$"),
    ("src/wsm-guest/firstboot", r".*\.(sh|plist|conf)$"),
    ("src/wsm-guest/provision", r"^wsm-(network|offline)-setup\.sh$"),   # offline: macOS 27 build, data step
    ("src/wsm-guest/macos27", r".*\.(sh|plist)$"),   # wsmg macos27 (docs/macos27.md)
    ("src/wsm-guest/wsmg", r"^(VERSION|MIN_HOST_VERSION)$"),
    ("src/wsm-guest/eas", r".*\.cjs$"),       # local EAS build caches (docs/eas-prestage.md), run with node
    ("src/wsm-guest/eas/lib", r".*\.cjs$"),
    ("src/wsm-guest-agent", r".*\.(c|h|m|sh|plist)$|^Makefile$"),
    ("src/wsm-guest-agent/common", r".*\.(c|h)$"),
    ("src/wsm-guest-agent/grants", r".*\.(sh|conf)$"),
    ("src/wsm-guest-agent/link_router", r".*\.(c|h|m|sh|plist|json)$"),
    ("src/wsm-guest-agent/notify", r".*\.(c|h|m|plist)$"),
    ("src/wsm-guest-agent/companion", r".*\.(c|h|m|sh|plist)$"),
    # adaptive memory (docs/adaptive-memory.md): wsm-memd and the part of libwsmbus + the bus contract it links
    ("src/wsm-guest-agent/memory", r".*\.(c|h)$"),
    ("src/wsm-guest-agent/bus", r"^wsm_bus_(client|ring)\.(c|h)$|^wsm_bus_uc\.h$"),
    # window pictures over the bus (docs/window-bus.md): wsm-winbus, its relay core and the class payloads
    ("src/wsm-guest-agent/window", r".*\.(c|h|plist)$"),
    # the watchdog mode of wsm-agent (docs/guest-watchdog.md): crash / panic reports, crash loops, load
    ("src/wsm-guest-agent/watchdog", r".*\.(c|h|plist)$"),
    ("src/wsm-runtime/include/wsm/bus", r"^wsm_bus_(proto|devices)\.h$"),
    ("packaging/qemu/virtio-fs-wsm/real-mac", r".*\.(sh|plist)$"),   # wsmfs mount at boot (wsmg fs)
    ("packaging/qemu/virtio-fs-wsm", r"^inject-kext\.sh$"),   # puts WsmBus.kext into OpenCore (wsmg memory kext install)
    ("src/wsm-guest/dev", r"^wsm-dev\.mjs$"),   # wsm dev's Mac helper (wsmg dev; docs/wsm-dev.md)
]
TEXT_EXT = (".sh", ".c", ".h", ".m", ".mjs", ".plist", ".json", ".conf", ".txt", ".cjs")

# Old file name -> wsmg subcommand. shims/<old name> runs `wsmg <subcommand> "$@"`.
LEGACY = {
    "wsm-trim.sh": "trim",
    "wsm-desktop.sh": "desktop",
    "wsm-icon-masters.sh": "icons",
    "wsm-system-icons.sh": "system-icons",
    "wsm-app-check.sh": "app-check",
    "wsm-install.sh": "install-app",
    "wsm-shrink.sh": "shrink",
    "wsm-sim-tune.sh": "sim-tune",
    "wsm-fullsession-account.sh": "fullsession-account",
    "wsm-grants.sh": "grants",
    "wsm-sip.sh": "sip",
    "wsm-signing.sh": "signing",
    "wsm-sign-file.sh": "sign-file",
    "wsm-firstboot.sh": "firstboot",
    "wsm-stage-firstboot.sh": "stage-firstboot",
    "wsm-network-setup.sh": "network-setup",
    "install-notify.sh": "notify",
    "install-link-router.sh": "link",
    "build-all.sh": "build",
    # The compiled helpers are modes of ONE executable, wsm-agent (src/wsm-guest-agent/wsm_agent_main.m): TCC grants
    # belong to one path. The old program names stay as shims for people and older callers.
    "wsm-agent": "agent",           # wsm-agent <mode> ARGS
    "wsm-guest-agent": None,        # passes every argument through (pump, bridge, drain, cmd, route ...)
    "wsm_winshot": "winshot",
    "wsm_netwatch": "netwatch",
    "wsm_notify": "notify-tap",
    "wsm_apps": "apps-raw",
}

SHIM = """#!/bin/sh
# Legacy name kept by the WSM guest bundle (docs/guest-bundle.md): runs `wsmg {cmd}`.
d=$(cd -P "$(dirname "$0")/.." && pwd -P)
exec /bin/sh "$d/wsmg" {argv}"$@"
"""


def read_text_file(path):
    with open(path, "rb") as f:
        data = f.read()
    return data.replace(b"\r\n", b"\n")


def collect(root, prebuilt):
    files = {}   # payload path -> (bytes, mode)
    for rel_dir, pattern in SOURCES:
        d = os.path.join(root, rel_dir)
        if not os.path.isdir(d):
            continue
        rx = re.compile(pattern)
        for name in sorted(os.listdir(d)):
            full = os.path.join(d, name)
            if not os.path.isfile(full) or name.startswith(".") or not rx.search(name):
                continue
            p = rel_dir + "/" + name
            mode = "755" if name.endswith(".sh") else "644"
            files[p] = (read_text_file(full), mode)
    wsmg = os.path.join(root, "src/wsm-guest/wsmg/wsmg")
    files["wsmg"] = (read_text_file(wsmg), "755")
    for old, cmd in LEGACY.items():
        if cmd is None:
            body = SHIM.replace("{cmd}", "<args>").replace("{argv}", "")
        elif cmd == "apps-raw":
            body = SHIM.replace("{cmd}", "apps-raw").replace("{argv}", "apps-raw ")
        else:
            body = SHIM.replace("{cmd}", cmd).replace("{argv}", cmd + " ")
        files["shims/" + old] = (body.encode(), "755")
    if prebuilt:
        for dirpath, dirnames, filenames in os.walk(prebuilt):
            dirnames.sort()
            for name in sorted(filenames):
                full = os.path.join(dirpath, name)
                rel = os.path.relpath(full, prebuilt).replace(os.sep, "/")
                if os.path.islink(full):
                    raise SystemExit("prebuilt: symbolic links are not supported: " + rel)
                # Payload paths have no spaces (wsmg parses the manifest with sed), but two app bundles do
                # ("WSM Companion.app", "WSM Link Router.app"): a space in the top-level name is carried as
                # "+", and wsmg turns it back after copying bin/. Spaces deeper down are not supported.
                top, _, rest = rel.partition("/")
                if "+" in rel or " " in rest:
                    raise SystemExit("prebuilt: unsupported name (no '+', spaces only in top-level names): " + rel)
                rel = top.replace(" ", "+") + ("/" + rest if rest else "")
                with open(full, "rb") as f:
                    data = f.read()
                is_exec = os.access(full, os.X_OK) or "/Contents/MacOS/" in "/" + rel
                files["bin/" + rel] = (data, "755" if is_exec else "644")
    for p in files:
        if not PATH_RE.match(p) or ".." in p.split("/"):
            raise SystemExit("unsupported path in payload (letters, digits, ._/+- only): " + p)
    return files


def manifest_text(version, min_host, files):
    entries = []
    for p in sorted(files):
        data, mode = files[p]
        entries.append((p, mode, len(data), hashlib.sha256(data).hexdigest()))
    cid = hashlib.sha256("".join("%s %s %s\n" % (h, m, p) for p, m, _, h in entries).encode()).hexdigest()
    lines = ['{', '  "schema": 1,', '  "name": "wsm-guest",', '  "version": "%s",' % version,
             '  "min_host_version": "%s",' % min_host, '  "min_macos": "%s",' % MIN_MACOS,
             '  "content_id": "%s",' % cid, '  "files": [']
    for i, (p, mode, size, h) in enumerate(entries):
        lines.append('    {"path": "%s", "mode": "%s", "size": %d, "sha256": "%s"}%s'
                     % (p, mode, size, h, "," if i + 1 < len(entries) else ""))
    lines += ['  ]', '}', '']
    text = "\n".join(lines)
    json.loads(text)   # must stay valid JSON
    return text, cid


def write_zip(path, top, files, manifest):
    tmp = path + ".tmp"
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        items = dict(files)
        items["guest-manifest.json"] = (manifest.encode(), "644")
        for p in sorted(items):
            data, mode = items[p]
            info = zipfile.ZipInfo(top + "/" + p, ZIP_TIME)
            info.create_system = 3
            info.external_attr = (0o100000 | int(mode, 8)) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(info, data, compresslevel=9)
    os.replace(tmp, path)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--root", default=os.path.dirname(here))
    ap.add_argument("--out", default=None)
    ap.add_argument("--version", default=None)
    ap.add_argument("--min-host", default=None)
    ap.add_argument("--prebuilt", default=None, help="directory of helpers built on a Mac (becomes bin/)")
    ap.add_argument("--stage", default=None, help="also write the unpacked payload here")
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    cfg = os.path.join(root, "src/wsm-guest/wsmg")
    version = a.version or open(os.path.join(cfg, "VERSION")).read().strip()
    min_host = a.min_host or open(os.path.join(cfg, "MIN_HOST_VERSION")).read().strip()
    for label, v in (("version", version), ("min host version", min_host)):
        if not VERSION_RE.match(v):
            raise SystemExit("bad %s: %r" % (label, v))
    files = collect(root, a.prebuilt)
    manifest, cid = manifest_text(version, min_host, files)
    out = os.path.abspath(a.out or os.path.join(root, "dist", "guest"))
    os.makedirs(out, exist_ok=True)
    top = "wsm-guest-" + version
    zip_name = top + ".zip"
    zip_path = os.path.join(out, zip_name)
    write_zip(zip_path, top, files, manifest)
    with open(zip_path, "rb") as f:
        zdata = f.read()
    index = {"version": version, "content_id": cid, "min_host_version": min_host, "zip": zip_name,
             "zip_sha256": hashlib.sha256(zdata).hexdigest(), "zip_size": len(zdata)}
    with open(os.path.join(out, "wsm-guest.json"), "w", newline="\n") as f:
        f.write(json.dumps(index, indent=2, sort_keys=True) + "\n")
    if a.stage:
        for p, (data, mode) in list(files.items()) + [("guest-manifest.json", (manifest.encode(), "644"))]:
            dst = os.path.join(a.stage, *p.split("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as f:
                f.write(data)
            os.chmod(dst, int(mode, 8))
    print(json.dumps(index, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
