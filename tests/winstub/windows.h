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
