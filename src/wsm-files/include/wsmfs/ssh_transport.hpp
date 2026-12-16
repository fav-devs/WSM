// Runs `ssh.exe -s ... sftp` and exposes its stdin/stdout as an sftp Transport.
#pragma once
#include "wsmfs/sftp.hpp"
#include <filesystem>
#include <memory>
#include <string>

namespace wsmfs {

struct SshOptions {
    std::filesystem::path ssh_exe;
    std::filesystem::path key;
    int port = 2222;
    std::string user = "wsm";
    std::string host = "127.0.0.1";     // only loopback is ever accepted
    int connect_timeout_s = 5;
};

// Mirrors the options WSM's window_streamer uses (IdentitiesOnly, BatchMode, no host-key file,
// keepalives) plus -F NUL so no user config (ProxyCommand, ControlMaster...) can interfere.
std::wstring build_ssh_command_line(const SshOptions& o);
// Returns null if the options are refused or the process cannot start.
std::unique_ptr<Transport> spawn_ssh_sftp(const SshOptions& o);
// Runs one read-only command on the guest (no sftp) and collects stdout (capped at 4 MiB). Returns 0 on success,
// otherwise a wsmfs::Code (TIMEOUT, NO_CONNECTION, FAILURE for a non-empty-stderr/failed command).
int ssh_exec(const SshOptions& o, const std::string& command, std::string& out, int timeout_ms);

}  // namespace wsmfs
