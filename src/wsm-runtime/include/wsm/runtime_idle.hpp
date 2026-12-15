#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wsm::runtime {
inline bool runtime_idle_ready(bool running, bool desktop_ready, size_t windows, bool busy,
                               int64_t quiet_ms) {
    return running && desktop_ready && windows == 0 && !busy && quiet_ms > 180000;
}
// Work in the Mac that needs no window input (a build, a dev server, a download, audio). Run just before an idle pause;
// any output means "leave it running". Two sources: known tools, and the apps that tell macOS not to sleep (audio,
// downloads, browsers). Each process pattern has a [bracket] so it can't match the shell that carries this command line.
inline constexpr const char* kGuestWorkingCommand =
    "{ pgrep -f '[x]codebuild( |$)|[m]acbuild[.]mjs|[e]as-cli-local-build|[e]as build|[e]xpo (start|run)|[p]od install|"
    "[g]radlew|[s]wift-build|[s]wift-frontend|[b]un (install|run)|[n]pm (ci|install|run)|[v]ite( |$)|[n]ext dev|[m]etro|"
    "[g]it (clone|fetch|pull|push)|[c]url |[w]get |[s]oftwareupdate -|[c]affeinate'; "
    "pmset -g assertions | grep -E '[(](coreaudiod|caffeinate|storedownloadd|appstored|Safari|Google Chrome|firefox)[)]' | "
    "grep Prevent; } | head -1; true";
// A compile is running (not just a dev server): while it is, adaptive memory is held off, so the Mac keeps all its
// RAM instead of paying to fault back what the balloon gave to Windows.
inline constexpr const char* kGuestBuildingCommand =
    "pgrep -f '[x]codebuild( |$)|[e]as-cli-local-build|[e]as build|[p]od install|[g]radlew|[s]wift-build|[s]wift-frontend' "
    "| head -1; true";
inline bool compact_requested(std::string_view marker) {
    return marker == "asked\n" || marker == "asked\r\n" || marker == "asked";
}
inline bool maintenance_can_shutdown(uint64_t started, uint64_t current, bool desktop_ready,
                                     size_t windows, bool busy) {
    return started == current && desktop_ready && windows == 0 && !busy;
}
}
