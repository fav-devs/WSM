#!/usr/bin/env python3
"""Check relative links and image paths in the repository's Markdown files.

    python3 tools/check-doc-links.py [root]

Checks every Markdown link `[text](target)`, image `![alt](target)`, HTML `src=`/`href=` attribute and reference
definition `[id]: target` in *.md files (skipping build output and third-party folders). For a relative target it
checks that the file or folder exists and, for `file.md#anchor`, that the anchor matches a heading of that file
(GitHub's slug rules). External URLs (http, https, mailto) are not fetched. Exit code 0: all good, 1: broken links.
"""
import os
import re
import sys
import urllib.parse

SKIP_DIRS = {".git", "build", "dist", "node_modules", "third_party", "toolchains", "vendor", "cache", "runtime", "bin", "obj"}
LINK = re.compile(r"!?\[(?:[^\[\]]|\[[^\]]*\])*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
HTML = re.compile(r"""\b(?:src|href)\s*=\s*["']([^"']+)["']""", re.I)
REFDEF = re.compile(r"^\s{0,3}\[[^\]]+\]:\s*<?(\S+?)>?(?:\s|$)", re.M)
FENCE = re.compile(r"^(```|~~~)")


def slugify(heading):
    """GitHub-style anchor for a heading text."""
    text = re.sub(r"<[^>]+>", "", heading)              # inline HTML
    text = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", text)  # links -> their text
    text = text.replace("`", "").strip().lower()
    text = re.sub(r"[^\w\- ]", "", text, flags=re.UNICODE)
    return text.replace(" ", "-")


def anchors_of(path, cache={}):
    if path in cache:
        return cache[path]
    found, counts, in_fence = set(), {}, False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if FENCE.match(line.strip()):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            m = re.match(r"^\s{0,3}#{1,6}\s+(.*?)\s*#*\s*$", line)
            if m:
                base = slugify(m.group(1))
                n = counts.get(base, 0)
                counts[base] = n + 1
                found.add(base if n == 0 else f"{base}-{n}")
            for a in re.findall(r"""<a\s+(?:name|id)=["']([^"']+)["']""", line):
                found.add(a)
    cache[path] = found
    return found


def strip_code(text):
    """Blank out fenced code blocks and inline code so links inside them are ignored."""
    out, in_fence = [], False
    for line in text.splitlines(keepends=True):
        if FENCE.match(line.strip()):
            in_fence = not in_fence
            out.append("\n")
            continue
        out.append("\n" if in_fence else re.sub(r"`[^`\n]*`", "``", line))
    return "".join(out)


def check_file(md, root):
    problems = []
    with open(md, encoding="utf-8", errors="replace") as f:
        text = strip_code(f.read())
    targets = LINK.findall(text) + HTML.findall(text) + REFDEF.findall(text)
    for target in targets:
        if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I) or target.startswith("//"):
            continue                                     # http:, https:, mailto:, ...
        path_part, _, anchor = target.partition("#")
        path_part = urllib.parse.unquote(path_part.split("?")[0])
        if path_part == "":
            dest = md
        elif path_part.startswith("/"):
            dest = os.path.join(root, path_part.lstrip("/"))
        else:
            dest = os.path.normpath(os.path.join(os.path.dirname(md), path_part))
        rel = os.path.relpath(md, root)
        if not os.path.exists(dest):
            problems.append(f"{rel}: missing target {target}")
            continue
        if anchor and dest.endswith(".md") and os.path.isfile(dest):
            if urllib.parse.unquote(anchor).lower() not in anchors_of(dest):
                problems.append(f"{rel}: missing anchor {target}")
    return problems


def main():
    root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), ".."))
    problems, files = [], 0
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for name in filenames:
            if name.lower().endswith(".md"):
                files += 1
                problems += check_file(os.path.join(dirpath, name), root)
    for p in problems:
        print(p)
    print(f"{files} Markdown files checked, {len(problems)} broken link(s).")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
