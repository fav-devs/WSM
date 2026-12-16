// The Mac's command line on Windows, and the agent-facing verbs of wsm.exe (docs/mac-shell.md, docs/agents.md):
//
//   wsm [shell] | wsm exec ... | wsm -- CMD | wsm path ...       a WSL-style shell and commands
//   wsm start|stop|sleep|wake|status|wait [--json]              the Mac's power, for scripts
//   wsm terminal install|remove|status | wsm ssh-forget
//   wsm mcp                                                     the MCP server (stdio)
//   wsm ui ... | wsm screenshot ...                             the screen
//   wsm agent log|status|allow|deny|mcp-command                 the agent switches and their log
//   wsm build PROJECT ... | wsm build history [PROJECT]         a MacBuild build, timed and diagnosed (docs/wsm-build.md)
//   wsm dev [PROJECT] ... | wsm dev bench                       a fast JavaScript loop for Expo apps (dev_cli.inc)
//
// Windows only. The logic is in the tested headers (mac_shell.hpp, agent_policy.hpp, mcp_server.hpp); this
// file is the Win32 part: processes, pipes, the console and wsmd calls.
#pragma once
#include <string>

namespace wsm::agentcli {

// One request to wsmd (wsm_cli.cpp's daemon_call): the HTTP status (0: wsmd isn't running) and the body.
using DaemonCall = int (*)(const std::string& method, const std::string& path, const std::string& body, std::string& out);

// Reads the command line (UTF-16, so non-ASCII arguments survive) and runs it when the verb is one of the
// above, or when there is none (a shell, like wsl.exe). False: not ours, wsm_cli.cpp goes on.
bool dispatch(DaemonCall call, int& exit_code);

// The usage lines for these verbs.
const char* usage_text();

}  // namespace wsm::agentcli
