// A child started through create_owned_process_with_handles_a (what RuntimeHost uses to start reims-ctl, and
// through it QEMU) must not inherit any other inheritable handle of the daemon, in particular a listening
// socket. The control case shows the old way (plain bInheritHandles = TRUE) does leak it.
#include "wsm/child_processes.hpp"

#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static bool valid_here(unsigned long long v) {
    DWORD flags = 0;
    return GetHandleInformation(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(v)), &flags) != 0;
}

static int run_child(bool with_list, SOCKET a, SOCKET b) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char exe_a[MAX_PATH]{};
    WideCharToMultiByte(CP_ACP, 0, exe, -1, exe_a, MAX_PATH, nullptr, nullptr);
    std::string cmd = std::string("\"") + exe_a + "\" --probe " + std::to_string(static_cast<unsigned long long>(a)) + " " + std::to_string(static_cast<unsigned long long>(b));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE nul_in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE nul_out = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul_in; si.hStdOutput = nul_out; si.hStdError = nul_out;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back(0);
    BOOL ok = with_list
        ? create_owned_process_with_handles_a(nullptr, line.data(), CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi, {nul_in, nul_out, nul_out})
        : create_owned_process_a(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(nul_in); CloseHandle(nul_out);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = 99;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return static_cast<int>(code);
}

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--probe") {         // the child: bit 0 = first handle valid, bit 1 = second
        return (valid_here(std::strtoull(argv[2], nullptr, 10)) ? 1 : 0) | (valid_here(std::strtoull(argv[3], nullptr, 10)) ? 2 : 0);
    }
    WSADATA wd{};
    WSAStartup(MAKEWORD(2, 2), &wd);

    // A plain socket (inheritable by default, as the old listen sockets were) and one made non-inheritable by the helper.
    SOCKET legacy = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SetHandleInformation(reinterpret_cast<HANDLE>(legacy), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SOCKET fixed = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    make_noninheritable(fixed);
    // And one created the way the daemon now creates its listeners.
    SOCKET listener = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);

    auto inheritable = [](SOCKET s) { DWORD f = 0; GetHandleInformation(reinterpret_cast<HANDLE>(s), &f); return (f & HANDLE_FLAG_INHERIT) != 0; };
    CHECK(inheritable(legacy));
    CHECK(!inheritable(fixed));
    CHECK(!inheritable(listener));

    // Control: the old launch (inherit everything inheritable) hands the legacy socket to the child. (Exit code bit 0.)
    const int old_way = run_child(false, legacy, fixed);
    CHECK(old_way >= 0 && (old_way & 1) != 0);
    CHECK(old_way >= 0 && (old_way & 2) == 0);                     // a non-inheritable socket never leaks
    // The new launch passes only the standard handles: even an inheritable socket stays behind.
    const int new_way = run_child(true, legacy, fixed);
    CHECK(new_way == 0);
    std::cout << "plain bInheritHandles child saw: " << old_way << ", handle-list child saw: " << new_way << "\n";

    closesocket(legacy); closesocket(fixed); closesocket(listener);
    WSACleanup();
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "child launch with a handle list does not inherit listen sockets; non-inheritable sockets never leak.\n";
}
