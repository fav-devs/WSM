#!/usr/bin/env python3
"""Builds the first-boot provisioning payload for a new macOS guest (docs/unattended-setup.md).

The payload is what wsm-stage-firstboot.sh (Recovery) copies onto the new system and
wsm-firstboot.sh (first boot) reads:

    wsm-provision.conf        the manifest (key=value, parsed with a whitelist, never executed)
    shadowhash.plist          the account password as macOS stores it: salted PBKDF2-SHA512
    authorized_keys           WSM's ssh public key (optional)
    kcpassword                only with --autologin (opt-in; reversible obfuscation by design)
    wsm-firstboot.sh, com.wsm.firstboot.plist, wsm-stage-firstboot.sh
    agent/                    optional files from --agent-dir (bin/, LaunchAgents/, src/)

The plain password is read from a file or an environment variable and never written anywhere.

Output: a directory (--stage-dir; e.g. for QEMU's virtual FAT drive, like WSMPAYLOAD) and/or a
FAT16 disk image labelled WSMPROV (--image; attach read-only as a USB disk). On Windows without
Python, scripts/build-provision-image.ps1 builds the same payload with built-in tools (ISO).

    python scripts/build-provision-image.py --password-file pw.txt --authorized-keys id_ed25519.pub \\
        --language de-CH --locale de_CH --keyboard com.apple.keylayout.SwissGerman:"Swiss German" \\
        --timezone Europe/Zurich --image wsmprov.img
"""
import argparse
import base64
import hashlib
import os
import plistlib
import re
import secrets
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FIRSTBOOT = os.path.join(ROOT, "src", "wsm-guest", "firstboot")
sys.path.insert(0, HERE)
import wsm_fat  # noqa: E402

KC_KEY = bytes([0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F])
DEFAULT_ITERATIONS = 100000

# The same patterns wsm-firstboot.sh enforces (it re-checks everything).
PATTERNS = {
    "user_name": r"[a-z][a-z0-9_-]{0,30}",
    "user_full_name": r'[^"\\\x00-\x1f\x7f]{1,128}',
    "language": r"[a-z]{2,3}(-[A-Za-z0-9]{2,8}){0,3}",
    "locale": r"[a-z]{2,3}(_[A-Za-z0-9]{2,4}){0,2}",
    "keyboard_layout_id": r"-?[0-9]{1,6}",
    "keyboard_layout_name": r"[A-Za-z0-9 ._()/-]{1,64}",
    "keyboard_input_source": r"com\.apple\.keylayout\.[A-Za-z0-9._-]{1,64}",
    "timezone": r"[A-Za-z0-9_+-]{1,32}(/[A-Za-z0-9_+-]{1,32}){0,2}",
    "computer_name": r"[A-Za-z0-9][A-Za-z0-9 -]{0,62}",
}
RESERVED = {"root", "daemon", "nobody", "admin", "wheel", "staff", "guest", "everyone", "sudo"}


def shadow_hash_plist(password, iterations=DEFAULT_ITERATIONS, salt=None):
    """ShadowHashData as macOS stores it: {"SALTED-SHA512-PBKDF2": {entropy(128), iterations, salt(32)}}."""
    if salt is None:
        salt = secrets.token_bytes(32)
    entropy = hashlib.pbkdf2_hmac("sha512", password.encode("utf-8"), salt, iterations, dklen=128)
    return plistlib.dumps({"SALTED-SHA512-PBKDF2": {"entropy": entropy, "iterations": iterations, "salt": salt}},
                          fmt=plistlib.FMT_XML)


def verify_shadow_hash(plist_bytes, password):
    d = plistlib.loads(plist_bytes)["SALTED-SHA512-PBKDF2"]
    return hashlib.pbkdf2_hmac("sha512", password.encode("utf-8"), d["salt"], d["iterations"], dklen=128) == d["entropy"]


def kcpassword(password):
    """/etc/kcpassword: as provisioner.cpp's kcpassword() (NUL-terminated, padded to 12, XORed)."""
    b = password.encode("utf-8") + b"\0"
    while len(b) % 12:
        b += b"\0"
    return bytes(c ^ KC_KEY[i % len(KC_KEY)] for i, c in enumerate(b))


def check(key, value):
    if not re.fullmatch(PATTERNS[key], value):
        raise ValueError(f"invalid {key}: {value!r}")
    return value


def manifest_text(m):
    order = ["version", "user_name", "user_full_name", "user_uid", "user_admin", "user_shadow_hash",
             "ssh_authorized_keys", "remote_login", "language", "locale", "keyboard_layout_id",
             "keyboard_layout_name", "keyboard_input_source", "timezone", "computer_name", "install_agent",
             "skip_setup_assistant", "autologin", "autologin_kcpassword", "sudo_nopasswd", "memory_adaptive",
             "memory_limit_mib"]
    lines = ["# WSM provisioning manifest, written by scripts/build-provision-image.py"]
    lines += [f"{k}={m[k]}" for k in order if m.get(k) not in (None, "")]
    return "\n".join(lines) + "\n"


def build_payload(out_dir, opts, password):
    """Writes the payload files into out_dir (must be empty or missing). Returns the manifest dict."""
    user = check("user_name", opts.user)
    if user in RESERVED:
        raise ValueError(f"reserved user name {user}")
    if not 501 <= opts.uid <= 599:
        raise ValueError("uid must be 501..599")
    if not password:
        raise ValueError("empty password")
    m = {"version": "1", "user_name": user, "user_full_name": check("user_full_name", opts.full_name or user),
         "user_uid": str(opts.uid), "user_admin": "no" if opts.no_admin else "yes",
         "user_shadow_hash": "shadowhash.plist", "install_agent": "yes", "skip_setup_assistant": "yes",
         "autologin": "yes" if opts.autologin else "no", "sudo_nopasswd": "yes" if opts.sudo_nopasswd else "no",
         "memory_adaptive": "no" if opts.memory == "off" else "yes"}
    if opts.memory_limit_mib:
        if not 2048 <= opts.memory_limit_mib <= 4194304:
            raise ValueError("--memory-limit-mib must be 2048..4194304 (0 = no limit)")
        m["memory_limit_mib"] = str(opts.memory_limit_mib)
    for key, val in (("language", opts.language), ("locale", opts.locale), ("timezone", opts.timezone),
                     ("computer_name", opts.computer_name)):
        if val:
            m[key] = check(key, val)
    if opts.keyboard:
        source, _, name = opts.keyboard.partition(":")
        m["keyboard_input_source"] = check("keyboard_input_source", source)
        m["keyboard_layout_name"] = check("keyboard_layout_name", name or source.rsplit(".", 1)[-1])
    if opts.keyboard_id is not None:
        m["keyboard_layout_id"] = check("keyboard_layout_id", str(opts.keyboard_id))
    os.makedirs(out_dir, exist_ok=True)
    if os.listdir(out_dir):
        raise ValueError(f"{out_dir} is not empty")

    def put(name, data, mode=0o600):
        path = os.path.join(out_dir, name)
        with open(path, "wb") as f:
            f.write(data)
        os.chmod(path, mode)

    put("shadowhash.plist", shadow_hash_plist(password, opts.iterations))
    if opts.authorized_keys:
        with open(opts.authorized_keys, "rb") as f:
            keys = f.read().replace(b"\r\n", b"\n")
        if not re.match(rb"^(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp\d+) [A-Za-z0-9+/=]+", keys):
            raise ValueError("--authorized-keys does not look like an OpenSSH public key")
        put("authorized_keys", keys, 0o644)
        m["ssh_authorized_keys"] = "authorized_keys"
        m["remote_login"] = "yes"
    if opts.autologin:
        put("kcpassword", kcpassword(password))
        m["autologin_kcpassword"] = "kcpassword"
    for name in ("wsm-firstboot.sh", "wsm-stage-firstboot.sh", "com.wsm.firstboot.plist"):
        shutil.copyfile(os.path.join(FIRSTBOOT, name), os.path.join(out_dir, name))
    if opts.agent_dir:
        shutil.copytree(opts.agent_dir, os.path.join(out_dir, "agent"))
    put("wsm-provision.conf", manifest_text(m).encode("ascii"), 0o644)
    return m


def read_password(opts):
    if opts.password_file:
        with open(opts.password_file, "r", encoding="utf-8") as f:
            pw = f.read()
    elif opts.password_env:
        pw = os.environ.get(opts.password_env, "")
    else:
        raise ValueError("give --password-file or --password-env")
    return pw.rstrip("\r\n")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--stage-dir", help="write the payload into this (new or empty) directory")
    ap.add_argument("--image", help="write a FAT16 disk image (label WSMPROV)")
    ap.add_argument("--label", default="WSMPROV")
    ap.add_argument("--user", default="wsm")
    ap.add_argument("--full-name")
    ap.add_argument("--uid", type=int, default=501)
    ap.add_argument("--no-admin", action="store_true")
    ap.add_argument("--password-file")
    ap.add_argument("--password-env", help="name of an environment variable holding the password")
    ap.add_argument("--iterations", type=int, default=DEFAULT_ITERATIONS)
    ap.add_argument("--authorized-keys")
    ap.add_argument("--language")
    ap.add_argument("--locale")
    ap.add_argument("--keyboard", help="input source id[:layout name], e.g. com.apple.keylayout.German:German")
    ap.add_argument("--keyboard-id", type=int)
    ap.add_argument("--timezone")
    ap.add_argument("--computer-name")
    ap.add_argument("--agent-dir", help="directory with bin/, LaunchAgents/, src/ to install")
    ap.add_argument("--autologin", action="store_true", help="opt in: automatic login (writes kcpassword)")
    ap.add_argument("--sudo-nopasswd", action="store_true", help="opt in: password-less sudo")
    ap.add_argument("--memory", choices=("on", "off"), default="on",
                    help="adaptive memory (docs/adaptive-memory.md): on by default, set up once the guest tools are in")
    ap.add_argument("--memory-limit-mib", type=int, default=0, help="largest allowance macOS gets (0 = none)")
    ap.add_argument("--dry-run", action="store_true", help="print the manifest only")
    opts = ap.parse_args(argv)
    if not (opts.stage_dir or opts.image or opts.dry_run):
        ap.error("give --stage-dir and/or --image (or --dry-run)")
    if opts.iterations < 10000:
        ap.error("--iterations below 10000 is too weak")
    try:
        password = read_password(opts)
        with tempfile.TemporaryDirectory() as tmp:
            stage = opts.stage_dir or os.path.join(tmp, "payload")
            if opts.dry_run:
                stage = os.path.join(tmp, "payload")
            m = build_payload(stage, opts, password)
            if opts.dry_run:
                sys.stdout.write(manifest_text(m))
                return 0
            if opts.image:
                wsm_fat.build_image(stage, opts.image, label=opts.label)
                print(f"image: {opts.image} ({opts.label})")
            if opts.stage_dir:
                print(f"payload: {opts.stage_dir}")
    except (ValueError, OSError) as e:
        print(f"build-provision-image: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
