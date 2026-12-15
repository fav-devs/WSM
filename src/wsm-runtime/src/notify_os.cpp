// OS side of Mac notifications and link handoff: toasts (WinRT, unpackaged app with an AUMID shortcut),
// Focus Assist, protocol handlers, ShellExecute. The rules are in notify_rules.hpp / link_rules.hpp.
#include "wsm/notify_service.hpp"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Notifications.h>

#include <filesystem>
#include <string>

namespace wsm::runtime {

namespace {
constexpr const wchar_t* kAumid = L"WSM.Notifications";

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring xml_escape(const std::wstring& w) {
    std::wstring o;
    for (wchar_t c : w) {
        switch (c) { case L'&': o += L"&amp;"; break; case L'<': o += L"&lt;"; break; case L'>': o += L"&gt;"; break;
                     case L'"': o += L"&quot;"; break; case L'\'': o += L"&apos;"; break; default: o.push_back(c); }
    }
    return o;
}

std::wstring xml_escape(const std::string& s) { return xml_escape(widen(s)); }

std::filesystem::path start_menu_programs() {
    PWSTR p = nullptr; std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

// The shortcut with the AUMID is what makes Windows accept toasts from an unpackaged exe.
bool ensure_aumid_shortcut(const std::string& bin_dir, std::string& err) {
    auto dir = start_menu_programs();
    if (dir.empty()) { err = "no Start menu folder"; return false; }
    auto lnk = dir / L"WSM Mac notifications.lnk";
    std::error_code ec;
    if (std::filesystem::exists(lnk, ec)) return true;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
            std::wstring exe = widen(bin_dir) + L"\\WsmManager.exe";
            link->SetPath(exe.c_str());
            link->SetDescription(L"Notifications from apps running in WSM");
            std::wstring ico = widen(bin_dir) + L"\\wsm.ico";
            if (std::filesystem::exists(ico, ec)) link->SetIconLocation(ico.c_str(), 0);
            Microsoft::WRL::ComPtr<IPropertyStore> props;
            if (SUCCEEDED(link.As(&props))) {
                PROPVARIANT pv;
                if (SUCCEEDED(InitPropVariantFromString(kAumid, &pv))) { props->SetValue(PKEY_AppUserModel_ID, pv); PropVariantClear(&pv); }
                props->Commit();
            }
            Microsoft::WRL::ComPtr<IPersistFile> pf;
            ok = SUCCEEDED(link.As(&pf)) && SUCCEEDED(pf->Save(lnk.wstring().c_str(), TRUE));
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    if (!ok) err = "could not create the notification shortcut";
    return ok;
}

bool set_key(const std::wstring& sub, const wchar_t* name, const std::wstring& value) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}
}  // namespace

// ---------------------------------------------------------------- Focus Assist

int query_focus_assist() {
    int state = -1;
    // Undocumented but long-stable: WNF_SHEL_QUIETHOURS_ACTIVE_PROFILE_CHANGED. Value 0 off, 1 priority only, 2 alarms only.
    using NtQ = LONG (NTAPI*)(const ULONG* state, void* type, void* scope, ULONG* stamp, void* buf, ULONG* size);
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        if (auto q = reinterpret_cast<NtQ>(GetProcAddress(nt, "NtQueryWnfStateData"))) {
            const ULONG name[2] = {0xA3BF1C75, 0x0D83063E};
            ULONG stamp = 0, buf = 0, size = sizeof(buf);
            if (q(name, nullptr, nullptr, &stamp, &buf, &size) >= 0 && buf <= 2) state = static_cast<int>(buf);
        }
    }
    // Documented: a full-screen app, a presentation or game mode also means "do not pop up".
    QUERY_USER_NOTIFICATION_STATE s;
    if (SUCCEEDED(SHQueryUserNotificationState(&s))) {
        if (s == QUNS_BUSY || s == QUNS_RUNNING_D3D_FULL_SCREEN || s == QUNS_PRESENTATION_MODE) return std::max(state, 1);
        if (state < 0) state = 0;
    }
    return state;
}

// ---------------------------------------------------------------- toast

bool show_toast(const std::string& bin_dir, const ToastRequest& r, std::string& err) {
    try {
        if (!ensure_aumid_shortcut(bin_dir, err)) return false;
        winrt::init_apartment(winrt::apartment_type::multi_threaded);   // no-op / benign if the thread is already initialised
    } catch (...) {}
    try {
        std::wstring x = L"<toast";
        if (!r.click_uri.empty()) x += L" activationType=\"protocol\" launch=\"" + xml_escape(r.click_uri) + L"\"";
        x += L"><visual><binding template=\"ToastGeneric\">";
        if (!r.icon_path.empty()) {
            std::wstring p = widen(r.icon_path);
            for (auto& c : p) if (c == L'\\') c = L'/';
            x += L"<image placement=\"appLogoOverride\" src=\"file:///" + xml_escape(p) + L"\"/>";
        }
        x += L"<text>" + xml_escape(r.title) + L"</text>";
        if (!r.line2.empty()) x += L"<text>" + xml_escape(r.line2) + L"</text>";
        if (!r.line3.empty()) x += L"<text>" + xml_escape(r.line3) + L"</text>";
        if (!r.app.empty()) x += L"<text placement=\"attribution\">" + xml_escape(r.app) + L"</text>";
        x += L"</binding></visual>";
        if (r.silent) x += L"<audio silent=\"true\"/>";
        x += L"</toast>";
        winrt::Windows::Data::Xml::Dom::XmlDocument doc;
        doc.LoadXml(x);
        winrt::Windows::UI::Notifications::ToastNotification toast(doc);
        if (!r.tag.empty()) {
            std::wstring t = widen(r.tag).substr(0, 60);
            toast.Tag(t); toast.Group(L"wsm");
        }
        winrt::Windows::UI::Notifications::ToastNotificationManager::CreateToastNotifier(kAumid).Show(toast);
        return true;
    } catch (const winrt::hresult_error& e) {
        err = "toast failed: " + std::string(winrt::to_string(e.message()));
        return false;
    } catch (...) {
        err = "toast failed";
        return false;
    }
}

// ---------------------------------------------------------------- protocol handlers

bool register_link_handlers(const std::string& bin_dir, std::string& err) {
    const std::wstring launch = L"\"" + widen(bin_dir) + L"\\wsmlaunch.exe\"";
    bool ok = true;
    for (const wchar_t* scheme : {L"wsm-app", L"wsm-open"}) {
        std::wstring base = std::wstring(L"Software\\Classes\\") + scheme;
        ok &= set_key(base, nullptr, std::wstring(L"URL:") + scheme + L" (WSM)");
        ok &= set_key(base, L"URL Protocol", L"");
        ok &= set_key(base + L"\\shell\\open\\command", nullptr, launch + L" \"%1\"");
    }
    // Explorer: right-click an internet shortcut (.url) -> Open in macOS. Does not change what a double-click does.
    const std::wstring verb = L"Software\\Classes\\InternetShortcut\\shell\\wsm-open-mac";
    ok &= set_key(verb, nullptr, L"Open in macOS");
    ok &= set_key(verb + L"\\command", nullptr, launch + L" --open-url-file \"%1\"");
    if (!ok) err = "could not write the registry entries";
    return ok;
}

void unregister_link_handlers() {
    for (const wchar_t* k : {L"Software\\Classes\\wsm-app", L"Software\\Classes\\wsm-open", L"Software\\Classes\\InternetShortcut\\shell\\wsm-open-mac"})
        RegDeleteTreeW(HKEY_CURRENT_USER, k);
}

bool open_url_on_windows(const std::string& url, std::string& err) {
    lk::ParsedUrl p;
    if (lk::check_url(url, &p) != lk::UrlCheck::Ok) { err = "URL not allowed"; return false; }   // last line of defence
    HINSTANCE h = ShellExecuteW(nullptr, L"open", widen(p.normalized).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(h) <= 32) { err = "Windows could not open the link"; return false; }
    return true;
}

}  // namespace wsm::runtime
