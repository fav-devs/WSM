#pragma once
#include <type_traits>
#include "windows.h"
#define COINIT_APARTMENTTHREADED 2
inline HRESULT CoInitializeEx(void*, DWORD) { return 0; }
inline void CoUninitialize() {}
inline void CoTaskMemFree(void*) {}
