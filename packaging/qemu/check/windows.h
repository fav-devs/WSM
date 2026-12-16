/* Linux compile-check shim for the few Win32 calls of wsm-bt.c and wsm-uvc.c (check-devices.sh); never a real build */
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef void *HANDLE; typedef int BOOL; typedef unsigned long DWORD; typedef size_t SIZE_T; typedef uint64_t ULONGLONG;
typedef struct { void *BaseAddress; void *AllocationBase; DWORD AllocationProtect; SIZE_T RegionSize; DWORD State, Protect, Type; } MEMORY_BASIC_INFORMATION;
#ifndef FALSE
#define FALSE 0
#endif
#ifndef TRUE
#define TRUE 1
#endif
#define FILE_MAP_READ 4
#define FILE_MAP_WRITE 2
#define SYNCHRONIZE 0x00100000L
#define EVENT_MODIFY_STATE 2
HANDLE OpenFileMappingA(DWORD, BOOL, const char *);
void *MapViewOfFile(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
SIZE_T VirtualQuery(const void *, MEMORY_BASIC_INFORMATION *, SIZE_T);
BOOL UnmapViewOfFile(const void *);
HANDLE OpenEventA(DWORD, BOOL, const char *);
BOOL SetEvent(HANDLE);
BOOL CloseHandle(HANDLE);
ULONGLONG GetTickCount64(void);
typedef void WaitObjectFunc(void *opaque);
int qemu_add_wait_object(HANDLE handle, WaitObjectFunc *func, void *opaque);
void qemu_del_wait_object(HANDLE handle, WaitObjectFunc *func, void *opaque);
