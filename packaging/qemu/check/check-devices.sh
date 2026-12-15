#!/bin/sh
# Compile-check WSM's Windows-only QEMU devices (wsm-bt, wsm-uvc) on Linux against a configured QEMU source tree, with
# QEMU's own warning flags and -Werror. Catches what a stub check cannot (a missing QEMU include, a changed API). Not a
# build: the few Win32 calls come from the windows.h shim next to this script.
#
#   git clone --depth 1 https://gitlab.com/qemu-project/qemu.git && cd qemu && mkdir build && cd build
#   ../configure --target-list=x86_64-softmmu --disable-docs --without-default-features --enable-tcg
#   ninja libsystem.a.p/hw_usb_desc.c.o          (generates the headers the devices need)
#   sh packaging/qemu/check/check-devices.sh /path/to/qemu/build
set -eu
B=${1:?usage: check-devices.sh <configured QEMU build dir>}
R=$(cd "$(dirname "$0")/../../.." && pwd)
SHIM=$R/packaging/qemu/check
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
check() {   # check <device.c> <include dir>...
    src=$1
    shift
    sed 's|^#error .*||; s|#include <windows.h>|#include "windows.h"|' "$src" > "$T/x.c"
    inc=""
    for i in "$@"; do inc="$inc -I$i"; done
    # shellcheck disable=SC2086,SC2046 # $inc and the glib flags are lists of flags
    (cd "$B" && cc -m64 -Ilibsystem.a.p -I. -I.. -Iqapi -Itrace -Iui $(pkg-config --cflags glib-2.0) -I../hw/usb -I"$SHIM" $inc \
        -std=gnu11 -O2 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -fno-strict-aliasing -fno-common -fwrapv -Wall -Werror \
        -Wempty-body -Wendif-labels -Wformat-security -Wignored-qualifiers -Wimplicit-fallthrough=2 -Winit-self \
        -Wmissing-prototypes -Wnested-externs -Wold-style-declaration -Wold-style-definition -Wredundant-decls \
        -Wshadow=local -Wstrict-prototypes -Wtype-limits -Wundef -Wvla -Wwrite-strings -Wno-missing-include-dirs \
        -Wno-psabi -Wno-shift-negative-value -iquote . -iquote .. -iquote ../include -iquote ../host/include/x86_64 \
        -iquote ../host/include/generic -DCONFIG_SOFTMMU -DCOMPILING_SYSTEM_VS_USER -fsyntax-only "$T/x.c")
    echo "ok: $(basename "$src")"
}
check "$R/packaging/qemu/wsm-bt/wsm-bt.c" "$R/packaging/qemu/wsm-bt" "$R/src/wsm-runtime/include/wsm/devices/bluetooth"
check "$R/packaging/qemu/wsm-uvc/wsm-uvc.c" "$R/packaging/qemu/wsm-uvc" "$R/src/wsm-runtime/include/wsm/devices/camera"
