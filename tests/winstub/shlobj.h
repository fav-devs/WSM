#pragma once
#include "windows.h"
#include "objbase.h"
// Shell: known folders, IShellLinkW, IPersistFile (only what the type check needs).
struct GUID { unsigned long a; unsigned short b, c; unsigned char d[8]; };
typedef const GUID& REFKNOWNFOLDERID;
typedef const GUID& REFCLSID;
typedef const GUID& REFIID;
inline const GUID FOLDERID_Programs{}, FOLDERID_Desktop{}, CLSID_ShellLink{};
typedef wchar_t* PWSTR;
inline HRESULT SHGetKnownFolderPath(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*) { return -1; }
#define SLGP_RAWPATH 4
#define STGM_READ 0
#define CLSCTX_INPROC_SERVER 1
struct IUnknown {
    virtual HRESULT QueryInterface(REFIID, void**) = 0;
    virtual unsigned long AddRef() = 0;
    virtual unsigned long Release() = 0;
    virtual ~IUnknown() = default;
};
struct WIN32_FIND_DATAW;
struct IShellLinkW : IUnknown {
    virtual HRESULT GetPath(wchar_t*, int, WIN32_FIND_DATAW*, DWORD) = 0;
    virtual HRESULT GetArguments(wchar_t*, int) = 0;
    virtual HRESULT GetIconLocation(wchar_t*, int, int*) = 0;
    virtual HRESULT GetDescription(wchar_t*, int) = 0;
    virtual HRESULT SetPath(LPCWSTR) = 0;
    virtual HRESULT SetWorkingDirectory(LPCWSTR) = 0;
    virtual HRESULT SetArguments(LPCWSTR) = 0;
    virtual HRESULT SetDescription(LPCWSTR) = 0;
    virtual HRESULT SetIconLocation(LPCWSTR, int) = 0;
};
struct IPersistFile : IUnknown {
    virtual HRESULT Load(LPCWSTR, DWORD) = 0;
    virtual HRESULT Save(LPCWSTR, BOOL) = 0;
};
template <typename T> inline const GUID& uuid_of() { static GUID g{}; return g; }
#define IID_PPV_ARGS(pp) uuid_of<std::remove_pointer_t<decltype(pp)>>(), reinterpret_cast<void**>(pp)
inline HRESULT CoCreateInstance(REFCLSID, IUnknown*, DWORD, REFIID, void**) { return -1; }
