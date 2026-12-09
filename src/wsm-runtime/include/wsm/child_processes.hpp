#pragma once
#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <mutex>
#include <vector>

namespace wsm::runtime {
// Explicitly enabled by wsmd. Children survive a daemon hot-swap; only the user's
// Quit WSM action terminates the job. Other WSM installations never join it.
inline std::mutex children_mutex;
inline HANDLE children_job = nullptr;
inline bool children_closing = false;
inline bool initialize_child_processes() {
    std::lock_guard<std::mutex> lock(children_mutex);
    if (!children_job) children_job = CreateJobObjectW(nullptr, nullptr);
    return children_job != nullptr;
}
inline BOOL create_owned_process_a(LPCSTR app, LPSTR line, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCSTR directory, LPSTARTUPINFOA startup, LPPROCESS_INFORMATION process) {
    std::lock_guard<std::mutex> lock(children_mutex);
    if (children_closing) { SetLastError(ERROR_SHUTDOWN_IN_PROGRESS); return FALSE; }
    if (!children_job) return CreateProcessA(app, line, process_security, thread_security, inherit,
                                             flags, environment, directory, startup, process);
    if (!CreateProcessA(app, line, process_security, thread_security, inherit, flags | CREATE_SUSPENDED,
                        environment, directory, startup, process)) return FALSE;
    if (!AssignProcessToJobObject(children_job, process->hProcess)) {
        const auto error = GetLastError();
        TerminateProcess(process->hProcess, 1);
        CloseHandle(process->hThread); CloseHandle(process->hProcess);
        *process = {}; SetLastError(error); return FALSE;
    }
    if (!(flags & CREATE_SUSPENDED)) ResumeThread(process->hThread);
    return TRUE;
}
// Like create_owned_process_a, but the child inherits ONLY `handles` (PROC_THREAD_ATTRIBUTE_HANDLE_LIST),
// never every inheritable handle of this process. A QEMU started through reims-ctl used to inherit
// wsmd's WebDAV listen socket (port 17422) this way and kept it after wsmd was restarted, which broke
// the Windows drives in macOS for 90 s per file. `handles` must contain the standard handles passed in
// `startup` (they are made inheritable by the caller); duplicates are removed.
inline BOOL create_owned_process_with_handles_a(LPCSTR app, LPSTR line, DWORD flags, LPVOID environment, LPCSTR directory,
    LPSTARTUPINFOA startup, LPPROCESS_INFORMATION process, std::vector<HANDLE> handles) {
    std::sort(handles.begin(), handles.end());
    handles.erase(std::unique(handles.begin(), handles.end()), handles.end());
    handles.erase(std::remove_if(handles.begin(), handles.end(), [](HANDLE h) { return !h || h == INVALID_HANDLE_VALUE; }), handles.end());
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> storage(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) return FALSE;
    BOOL ok = FALSE;
    if (handles.empty() || UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                                   handles.size() * sizeof(HANDLE), nullptr, nullptr)) {
        STARTUPINFOEXA ex{};
        ex.StartupInfo = *startup;
        ex.StartupInfo.cb = sizeof(ex);
        ex.lpAttributeList = handles.empty() ? nullptr : list;
        ok = create_owned_process_a(app, line, nullptr, nullptr, TRUE, flags | EXTENDED_STARTUPINFO_PRESENT, environment, directory,
                                    &ex.StartupInfo, process);
    }
    DeleteProcThreadAttributeList(list);
    return ok;
}
// A listening/accepted socket that child processes never inherit.
inline void make_noninheritable(SOCKET s) {
    if (s != INVALID_SOCKET) SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
}
inline void stop_child_processes() {
    std::lock_guard<std::mutex> lock(children_mutex);
    children_closing = true;
    if (children_job) TerminateJobObject(children_job, 0);
}
}
