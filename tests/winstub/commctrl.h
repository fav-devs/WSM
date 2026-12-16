#pragma once
#include "windows.h"
// TaskDialogIndirect's types (the launcher loads the function from comctl32 at run time).
typedef HRESULT (*PFTASKDIALOGCALLBACK)(HWND, UINT, WPARAM, LPARAM, LONG_PTR);
struct TASKDIALOG_BUTTON { int nButtonID; LPCWSTR pszButtonText; };
struct TASKDIALOGCONFIG {
    UINT cbSize; HWND hwndParent; HINSTANCE hInstance; DWORD dwFlags; DWORD dwCommonButtons; LPCWSTR pszWindowTitle;
    union { HICON hMainIcon; LPCWSTR pszMainIcon; };
    LPCWSTR pszMainInstruction; LPCWSTR pszContent; UINT cButtons; const TASKDIALOG_BUTTON* pButtons; int nDefaultButton;
    UINT cRadioButtons; const void* pRadioButtons; int nDefaultRadioButton; LPCWSTR pszVerificationText;
    LPCWSTR pszExpandedInformation; LPCWSTR pszExpandedControlText; LPCWSTR pszCollapsedControlText;
    union { HICON hFooterIcon; LPCWSTR pszFooterIcon; };
    LPCWSTR pszFooter; PFTASKDIALOGCALLBACK pfCallback; LONG_PTR lpCallbackData; UINT cxWidth;
};
enum { TDF_USE_HICON_MAIN = 0x2, TDF_ALLOW_DIALOG_CANCELLATION = 0x8, TDF_SHOW_PROGRESS_BAR = 0x200, TDF_SHOW_MARQUEE_PROGRESS_BAR = 0x400,
       TDF_CALLBACK_TIMER = 0x800, TDF_POSITION_RELATIVE_TO_WINDOW = 0x1000 };
enum { TDCBF_OK_BUTTON = 1, TDCBF_CANCEL_BUTTON = 8, TDCBF_CLOSE_BUTTON = 32 };
enum { TDN_CREATED = 0, TDN_TIMER = 4 };
enum { TDM_CLICK_BUTTON = 0x466, TDM_SET_PROGRESS_BAR_MARQUEE = 0x46B, TDM_SET_PROGRESS_BAR_RANGE = 0x469,
       TDM_SET_PROGRESS_BAR_POS = 0x46A, TDM_SET_ELEMENT_TEXT = 0x46C };
enum { TDE_CONTENT = 0 };
