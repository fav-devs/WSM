#pragma once
#include "propkey.h"
struct PROPVARIANT { unsigned short vt; void* p; };
inline HRESULT InitPropVariantFromString(LPCWSTR, PROPVARIANT*) { return -1; }
inline HRESULT PropVariantClear(PROPVARIANT*) { return 0; }
struct IPropertyStore : IUnknown {
    virtual HRESULT SetValue(const PROPERTYKEY&, const PROPVARIANT&) = 0;
    virtual HRESULT Commit() = 0;
};
