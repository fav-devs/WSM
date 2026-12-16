#!/bin/sh
# ShellCheck for the guest-side shell scripts written for this feature set (and their tests).
# Older zsh scripts in src/wsm-guest/agent (wsm-trim.sh, wsm-install.sh & co.) are zsh, which shellcheck does not support: they are only
# syntax-checked on a Mac (`zsh -n`).
#   sh tests/guest/shellcheck.sh <repo root>
set -eu
R=$1
files=$(cd "$R" && ls \
    src/wsm-guest-agent/install-notify.sh \
    src/wsm-guest-agent/build-notify.sh \
    src/wsm-guest-agent/grants/*.sh \
    src/wsm-guest-agent/link_router/*.sh \
    src/wsm-guest-agent/companion/*.sh \
    src/wsm-guest-agent/build-all.sh \
    src/wsm-guest/wsmg/wsmg \
    tests/guest/mock-wsmg/* \
    src/wsm-guest-agent/audio/*.sh \
    src/wsm-guest-agent/bus/kext/build.sh \
    src/wsm-guest-agent/camera/extension/build.sh \
    packaging/qemu/wsm-bus/add-to-tree.sh \
    packaging/qemu/wsm-uvc/add-to-tree.sh \
    packaging/qemu/wsm-bt/add-to-tree.sh \
    tests/guest/mock-oc/[a-z]* \
    packaging/qemu/check/check-devices.sh \
    tests/bus/*.sh \
    tests/memory/*.sh \
    src/wsm-guest/firstboot/*.sh \
    src/wsm-guest/agent/wsm-guest-config.sh \
    src/wsm-guest/agent/wsm-bt-*.sh \
    src/wsm-guest/agent/wsm-lib-*.sh \
    src/wsm-guest/agent/wsm-glass.sh \
    tests/guest/mock-glass/* \
    tests/guest/mock-apps/* \
    tests/guest/mock/nvram \
    tests/run-host-model-tests.sh \
    tests/guest/*.sh 2>/dev/null || true)
[ -n "$files" ] || { echo "no files"; exit 1; }
cd "$R"
# shellcheck disable=SC2086
shellcheck -x -S style $files
echo "shellcheck ok: $(echo "$files" | wc -w | tr -d ' ') files"
