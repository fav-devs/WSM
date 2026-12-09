#include "wsm/guest_script.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include <windows.h>
#include <vector>

namespace wsm::runtime {
int run_guest_script_stdin(const std::string& root, const std::string& script, std::string* out, uint32_t timeout_ms) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return -1;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) { CloseHandle(in_r); CloseHandle(in_w); return -1; }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    const std::string key = ssh_private_key_path(root);
    auto close_all = [&] { for (HANDLE h : {in_r, in_w, out_r, out_w}) if (h) CloseHandle(h); };
    if (key.empty()) { close_all(); return -1; }
    const std::string cmd = ssh_tool_command("ssh") + " -T -i \"" + key + "\" -p " + std::to_string(runtime_ssh_port(root)) +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ConnectTimeout=8 wsm@127.0.0.1 /bin/sh -s";
    STARTUPINFOA si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE; si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = out_w;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end()); line.push_back(0);
    const BOOL started = create_owned_process_a(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(in_r); in_r = nullptr; CloseHandle(out_w); out_w = nullptr;
    if (!started) { close_all(); return -1; }
    DWORD written = 0;
    const bool sent = WriteFile(in_w, script.data(), static_cast<DWORD>(script.size()), &written, nullptr) && written == script.size();
    CloseHandle(in_w); in_w = nullptr;
    std::string collected;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    DWORD code = 255; bool done = false;
    while (GetTickCount64() < deadline) {
        DWORD avail = 0;
        if (PeekNamedPipe(out_r, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            char buf[4096]; DWORD n = 0;
            if (ReadFile(out_r, buf, std::min<DWORD>(sizeof(buf), avail), &n, nullptr) && n && collected.size() < 65536) collected.append(buf, n);
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 25) == WAIT_OBJECT_0) { GetExitCodeProcess(pi.hProcess, &code); done = true; break; }
    }
    if (!done) { TerminateProcess(pi.hProcess, 255); WaitForSingleObject(pi.hProcess, 2000); }
    else {
        DWORD avail = 0, n = 0; char buf[4096];
        while (PeekNamedPipe(out_r, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(out_r, buf, std::min<DWORD>(sizeof(buf), avail), &n, nullptr) && n && collected.size() < 65536) collected.append(buf, n);
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); close_all();
    if (out) *out = collected;
    return sent ? static_cast<int>(code) : -1;
}
}
