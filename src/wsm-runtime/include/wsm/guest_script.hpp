#pragma once
#include <cstdint>
#include <string>

namespace wsm::runtime {
// Runs `script` as /bin/sh -s on the macOS runtime as the rootless user (ssh, key auth). The script travels on stdin, so
// secrets inside it never appear in a command line. Returns the script's exit code, 255 on timeout, -1 if it could not run.
// Output (stdout+stderr, at most 64 KiB) is stored in *out when given.
int run_guest_script_stdin(const std::string& wsm_root, const std::string& script, std::string* out, uint32_t timeout_ms);
}
