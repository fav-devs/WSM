#pragma once
#include "shlobj.h"
struct PROPERTYKEY { GUID fmtid; DWORD pid; };
inline const PROPERTYKEY PKEY_AppUserModel_ID{};
