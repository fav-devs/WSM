"""The host's window reporter (JXA inside window_streamer.cpp) runs `wsm-guest-agent pump` and
passes its N/U/A/M/L/B/D/P/G lines on. Checks that the hook is there and, when node is installed, that the
script still parses as JavaScript and reports a changed screen size (reporter_screen.js).
    python3 -I check_reporter.py <repo root> <tmp dir>"""
import os
import re
import shutil
import subprocess
import sys

root, tmp = sys.argv[1], sys.argv[2]
src = open(os.path.join(root, "src/wsm-runtime/src/window_streamer.cpp"), encoding="utf-8").read()
m = re.search(r'kWindowScript = R"JXA\((.*?)\)JXA"', src, re.S)
problems = []
if not m:
    problems.append("kWindowScript not found")
else:
    js = m.group(1)
    for needle in ('["pump"]', "/bin/wsm-guest-agent", "Library/Caches/WSM/host-commands",
                   "Library/Application Support/WSM/outbox", "/^[NUAMLBDPG] [A-Za-z0-9+\\/=]{4,}$/"):
        if needle not in js:
            problems.append("reporter hook: missing " + needle)
    node = shutil.which("node")
    if node:
        path = os.path.join(tmp, "reporter.js")
        with open(path, "w", encoding="utf-8") as f:
            f.write(js)
        r = subprocess.run([node, "--check", path], capture_output=True, text=True)
        if r.returncode:
            problems.append("reporter does not parse: " + r.stderr.strip())
        else:
            # Run its loop with stub macOS APIs: a display mode change is reported as a new "S" line.
            r = subprocess.run([node, os.path.join(os.path.dirname(os.path.abspath(__file__)), "reporter_screen.js"), path],
                               capture_output=True, text=True, timeout=60)
            if r.returncode:
                problems.append("reporter does not report a screen size change: " + (r.stdout + r.stderr).strip())
    else:
        print("node not installed: parse check skipped")
for p in problems:
    print("PROBLEM: " + p)
print("reporter hook ok" if not problems else "reporter hook FAILED")
sys.exit(1 if problems else 0)
