#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wsm::runtime {
inline bool runtime_idle_ready(bool running, bool desktop_ready, size_t windows, bool busy,
                               int64_t quiet_ms) {
    return running && desktop_ready && windows == 0 && !busy && quiet_ms > 180000;
}
// Work in the Mac that shows no window (a build started from a phone, a script or an agent, a dev server). Run just
// before an idle pause; any output means "leave it running". Each pattern has a [bracket] so it can't match the shell
// that carries this command line.
inline constexpr const char* kGuestWorkingCommand =
    "pgrep -f '[x]codebuild( |$)|[m]acbuild[.]mjs|[e]as-cli-local-build|[e]as build|[e]xpo (start|run)|[p]od install|"
    "[g]radlew|[s]wift-build|[s]wift-frontend|[b]un install|[n]pm (ci|install)' | head -1; true";
inline bool compact_requested(std::string_view marker) {
    return marker == "asked\n" || marker == "asked\r\n" || marker == "asked";
}
inline bool maintenance_can_shutdown(uint64_t started, uint64_t current, bool desktop_ready,
                                     size_t windows, bool busy) {
    return started == current && desktop_ready && windows == 0 && !busy;
}
}
