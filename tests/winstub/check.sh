#!/bin/sh
# Type-checks Windows-side WSM sources on Linux against the stub headers in this folder (nothing is linked or run).
# Usage: tests/winstub/check.sh [repo root]
set -eu
root=${1:-.}
cxx=${CXX:-g++}
status=0
for f in src/wsm-runtime/src/wsmfile_service.cpp src/wsm-runtime/src/wsm_config_cli.hpp src/wsm-runtime/src/app_library_service.cpp src/wsm-runtime/src/wsm_app_launcher.cpp; do
    [ -f "$root/$f" ] || continue
    if "$cxx" -std=c++20 -fsyntax-only -Wall -Wextra -Wno-unknown-pragmas -x c++ -I"$root/tests/winstub" -I"$root/src/wsm-runtime/include" -I"$root/src/wsm-runtime/src" -I"$root/src/wsm-core/include" "$root/$f"; then
        echo "ok   $f"
    else
        echo "FAIL $f"; status=1
    fi
done
exit $status
