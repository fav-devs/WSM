#pragma once
// Compile-check stub: just enough of the Windows API for the files listed in tests/winstub/check.sh to be type-checked
// on Linux (syntax, types, names). Nothing here runs; the real build is on Windows.
#include <cstddef>
#include <cstdint>
#include <cwchar>
typedef unsigned long DWORD;
typedef int BOOL;
typedef void* HANDLE;
typedef void* HWND;
typedef void* HKEY;
typedef void* HICON;
typedef void* HMODULE;
typedef long LONG;
typedef long HRESULT;
typedef unsigned short WORD;
typedef unsigned char BYTE;
typedef wchar_t WCHAR;
typedef const wchar_t* LPCWSTR;
typedef wchar_t* LPWSTR;
typedef const char* LPCSTR;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef unsigned int UINT;
typedef unsigned long long ULONGLONG;
#define WINAPI
#define TRUE 1
#define FALSE 0
#define MAX_PATH 260
#define MOVEFILE_REPLACE_EXISTING 1
#define MOVEFILE_WRITE_THROUGH 8
#define S_OK 0L
#define SUCCEEDED(h) ((h) >= 0)
#define FAILED(h) ((h) < 0)
#define ERROR_SUCCESS 0L
#define HKEY_CURRENT_USER ((HKEY)(uintptr_t)0x80000001)
#define KEY_READ 0x20019
#define KEY_WRITE 0x20006
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_DWORD 4
#define CREATE_NO_WINDOW 0x08000000
#define INFINITE 0xFFFFFFFF
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 258
#define SHCNE_ASSOCCHANGED 0x08000000L
#define SHCNF_IDLIST 0
#define CP_UTF8 65001
struct STARTUPINFOW { DWORD cb; DWORD dwFlags; WORD wShowWindow; };
struct PROCESS_INFORMATION { HANDLE hProcess; HANDLE hThread; DWORD dwProcessId; DWORD dwThreadId; };
inline BOOL MoveFileExW(LPCWSTR, LPCWSTR, DWORD) { return TRUE; }
inline DWORD GetEnvironmentVariableA(LPCSTR, char*, DWORD) { return 0; }
inline DWORD GetEnvironmentVariableW(LPCWSTR, wchar_t*, DWORD) { return 0; }
inline void Sleep(DWORD) {}
inline ULONGLONG GetTickCount64() { return 0; }
inline DWORD GetModuleFileNameW(HMODULE, wchar_t*, DWORD) { return 0; }
inline BOOL CloseHandle(HANDLE) { return TRUE; }
inline DWORD WaitForSingleObject(HANDLE, DWORD) { return 0; }
inline BOOL GetExitCodeProcess(HANDLE, DWORD*) { return TRUE; }
inline BOOL CreateProcessW(LPCWSTR, LPWSTR, void*, void*, BOOL, DWORD, void*, LPCWSTR, STARTUPINFOW*, PROCESS_INFORMATION*) { return FALSE; }
inline LONG RegCreateKeyExW(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, DWORD, void*, HKEY*, DWORD*) { return 0; }
inline LONG RegOpenKeyExW(HKEY, LPCWSTR, DWORD, DWORD, HKEY*) { return 0; }
inline LONG RegSetValueExW(HKEY, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD) { return 0; }
inline LONG RegQueryValueExW(HKEY, LPCWSTR, DWORD*, DWORD*, BYTE*, DWORD*) { return 0; }
inline LONG RegDeleteTreeW(HKEY, LPCWSTR) { return 0; }
inline LONG RegCloseKey(HKEY) { return 0; }
inline void SHChangeNotify(LONG, UINT, const void*, const void*) {}
inline int MultiByteToWideChar(UINT, DWORD, const char*, int, wchar_t*, int) { return 0; }
inline int WideCharToMultiByte(UINT, DWORD, const wchar_t*, int, char*, int, const char*, BOOL*) { return 0; }
#define CSIDL_LOCAL_APPDATA 0x001c
inline HRESULT SHGetFolderPathA(HWND, int, HANDLE, DWORD, char*) { return -1; }
inline DWORD GetModuleFileNameA(HMODULE, char*, DWORD) { return 0; }
struct SYSTEM_INFO { DWORD dwNumberOfProcessors; DWORD dwPageSize; };
inline void GetSystemInfo(SYSTEM_INFO* s) { s->dwNumberOfProcessors = 8; s->dwPageSize = 4096; }
struct MEMORYSTATUSEX { DWORD dwLength; DWORD dwMemoryLoad; ULONGLONG ullTotalPhys; ULONGLONG ullAvailPhys; };
inline BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* m) { m->ullTotalPhys = 16ull << 30; m->ullAvailPhys = 8ull << 30; return TRUE; }
// app_library_service.cpp
#define KEY_QUERY_VALUE 0x0001
#define KEY_SET_VALUE 0x0002
#define CP_ACP 0
struct SYSTEMTIME { WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; };
inline void GetLocalTime(SYSTEMTIME* t) { *t = SYSTEMTIME{}; }
inline LONG RegDeleteKeyW(HKEY, LPCWSTR) { return 0; }
inline LONG RegDeleteValueW(HKEY, LPCWSTR) { return 0; }
inline BOOL CreateHardLinkW(LPCWSTR, LPCWSTR, void*) { return FALSE; }
inline BOOL CopyFileExW(LPCWSTR, LPCWSTR, void*, void*, BOOL*, DWORD) { return FALSE; }
inline int _wcsicmp(const wchar_t* a, const wchar_t* b) { return std::wcscmp(a, b); }
// wsm_app_launcher.cpp
typedef void* HINSTANCE;
typedef intptr_t LONG_PTR;
typedef intptr_t LRESULT;
typedef void* FARPROC;
typedef wchar_t* PWSTR;
#define CALLBACK
#define MAKEWORD(a, b) ((WORD)(((BYTE)(a)) | ((WORD)((BYTE)(b))) << 8))
#define MAKELPARAM(l, h) ((LPARAM)(((WORD)(l)) | ((DWORD)((WORD)(h))) << 16))
#define DETACHED_PROCESS 0x8
#define MB_OK 0
#define MB_YESNO 4
#define MB_ICONWARNING 0x30
#define MB_ICONQUESTION 0x20
#define MB_SETFOREGROUND 0x10000
#define MB_TOPMOST 0x40000
#define IDOK 1
#define IDYES 6
#define ASFW_ANY ((DWORD)-1)
#define IMAGE_ICON 1
#define LR_LOADFROMFILE 0x10
inline int MessageBoxW(HWND, LPCWSTR, LPCWSTR, UINT) { return 0; }
inline LRESULT SendMessageW(HWND, UINT, WPARAM, LPARAM) { return 0; }
inline HMODULE LoadLibraryW(LPCWSTR) { return nullptr; }
inline FARPROC GetProcAddress(HMODULE, LPCSTR) { return nullptr; }
inline HANDLE LoadImageW(HINSTANCE, LPCWSTR, UINT, int, int, UINT) { return nullptr; }
inline BOOL DestroyIcon(HICON) { return TRUE; }
inline BOOL AllowSetForegroundWindow(DWORD) { return TRUE; }
inline DWORD GetPrivateProfileStringW(LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, DWORD, LPCWSTR) { return 0; }
inline LPWSTR GetCommandLineW() { return nullptr; }
