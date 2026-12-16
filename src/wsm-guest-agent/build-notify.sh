#!/bin/sh
# Kept for old callers: builds wsm-agent (the one executable that holds wsm_notify and wsm-guest-agent as modes,
# docs/guest-bundle.md) and its legacy-name shims, and signs it. A stable signature matters: TCC (Full Disk Access for
# the notify mode) remembers the code requirement, and an ad-hoc signature changes with every build, which silently
# drops the grant.
#
#   sh build-notify.sh [--out <dir>] [--dry-run]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/build
DRY=""
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT=$2; shift 2 ;;
        --dry-run) DRY=--dry-run; shift ;;
        *) echo "usage: $0 [--out <dir>] [--dry-run]" >&2; exit 2 ;;
    esac
done
# shellcheck disable=SC2086
exec sh "$HERE/build-all.sh" --out "$OUT" --only wsm-agent $DRY
