#!/bin/sh
# Builds and runs the portable host-side unit tests with g++ on Linux/macOS (no CMake, no Windows SDK):
# mac_apps_model, companion_model, sim_cli, guest_integration, guest_tool, guest_bundle, clip_model, drag_model, progress_model, mac_shell, agent_policy, mcp_server, full_session_model, winshot_protocol, window_owner, window_offsets, api_auth, mac_build, busy_leases, canvas (step B canvas display), second_display, dev_loop and dev_protocol (`wsm dev`; dev_protocol drives the real Mac helper with node, skipped without Node 22+). CMake runs the same tests on Windows.
#   sh tests/run-host-model-tests.sh [<out dir>]
set -eu
R=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$(mktemp -d "${TMPDIR:-/tmp}/wsm-host-tests.XXXXXX")}
CXX=${CXX:-g++}
FLAGS="-std=c++20 -Wall -Wextra -Werror -O1 -g -I$R/src/wsm-runtime/include"
if [ "${WSM_NO_SANITIZE:-0}" != 1 ]; then FLAGS="$FLAGS -fsanitize=address,undefined"; fi
mkdir -p "$OUT"
fail=0
for t in mac_apps companion sim_cli guest_integration guest_tool guest_bundle clip drag progress mac_shell agent_policy mcp_server full_session_model winshot_protocol window_owner window_offsets api_auth qmp_locate desktop canvas second_display mac_build busy_leases dev_loop dev_protocol; do
    extra=""
    [ "$t" = guest_bundle ] && extra="$R/src/wsm-runtime/src/guest_bundle.cpp"
    # shellcheck disable=SC2086  # FLAGS and extra are word lists
    if $CXX $FLAGS "$R/tests/wsm_${t}_tests.cpp" $extra -o "$OUT/wsm_${t}_tests"; then
        TMPDIR=$OUT "$OUT/wsm_${t}_tests" "$R" || fail=1
    else
        echo "build failed: wsm_${t}_tests" >&2; fail=1
    fi
done
[ "$fail" = 0 ] && echo "HOST MODEL TESTS PASSED" || echo "HOST MODEL TESTS FAILED"
exit "$fail"
