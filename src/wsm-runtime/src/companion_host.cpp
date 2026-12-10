// WSM Companion, the Windows half. See companion_host.hpp and docs/companion.md.
#include "companion_host.hpp"

#include <windows.h>
#include <appmodel.h>
#include <dwmapi.h>
#include <objbase.h>
#include <propkey.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <map>
#include <set>

#include "wsm/version.hpp"

#pragma comment(lib, "propsys.lib")

namespace wsm::runtime::companion_host {
namespace fs = std::filesystem;

namespace {
constexpr size_t kMaxApps = 400;
constexpr size_t kMaxWindows = 200;
constexpr int64_t kAppsCacheMs = 60 * 1000;

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

// COM for the calling thread, undone on scope exit when this call initialized it.
struct ComScope {
    HRESULT hr;
    ComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

// The program a shortcut starts ("" for a shortcut to a non-file target, a Store app say).
std::wstring shortcut_target(const std::wstring& lnk) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&link))))
        return {};
    std::wstring out;
    IPersistFile* file = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file)))) {
        if (SUCCEEDED(file->Load(lnk.c_str(), STGM_READ))) {
            wchar_t path[MAX_PATH]{};
            // SLGP_RAWPATH would leave %ProgramFiles% unexpanded; no resolve (that can search the disk).
            if (SUCCEEDED(link->GetPath(path, MAX_PATH, nullptr, 0)) && path[0]) out = path;
        }
        file->Release();
    }
    link->Release();
    return out;
}

bool skip_shortcut(const std::wstring& name_lower) {
    static const wchar_t* const noise[] = {L"uninstall", L"readme", L"read me", L"release notes", L"license", L"documentation",
                                           L"help", L"website", L"manual"};
    for (const wchar_t* n : noise) if (name_lower.find(n) != std::wstring::npos) return true;
    return false;
}

// Store apps: shell:AppsFolder entries whose AUMID is a packaged app's ("<family>!<app>"). Desktop
// programs are in there too; they come from the Start-menu shortcuts instead.
template <class F> void for_each_packaged_app(F&& f) {
    IShellItem* folder = nullptr;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder)))) return;
    IEnumShellItems* items = nullptr;
    if (SUCCEEDED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) {
        IShellItem* it = nullptr;
        while (items->Next(1, &it, nullptr) == S_OK) {
            IShellItem2* it2 = nullptr;
            PWSTR aumid = nullptr, name = nullptr;
            if (SUCCEEDED(it->QueryInterface(IID_PPV_ARGS(&it2)))) {
                it2->GetString(PKEY_AppUserModel_ID, &aumid);
                it2->Release();
            }
            it->GetDisplayName(SIGDN_NORMALDISPLAY, &name);
            const bool more = (aumid && name) ? f(narrow(aumid), std::wstring(name)) : true;
            if (aumid) CoTaskMemFree(aumid);
            if (name) CoTaskMemFree(name);
            it->Release();
            if (!more) break;
        }
        items->Release();
    }
    folder->Release();
}

std::string process_family(HANDLE h) {
    UINT32 n = 0;
    if (GetPackageFamilyName(h, &n, nullptr) != ERROR_INSUFFICIENT_BUFFER || n == 0) return {};
    std::wstring w(n, L'\0');
    if (GetPackageFamilyName(h, &n, w.data()) != ERROR_SUCCESS) return {};
    w.resize(n ? n - 1 : 0);
    return narrow(lower(w));
}

// The program's path and, for a packaged app, its package family (lower case).
std::wstring process_image(DWORD pid, std::string* family) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH * 4]{};
    DWORD n = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) out.assign(buf, n);
    if (family) *family = process_family(h);
    CloseHandle(h);
    return out;
}

struct WinScan {
    DWORD self = 0;
    std::vector<HWND> list;
};
BOOL CALLBACK collect_window(HWND h, LPARAM lp) {
    auto* scan = reinterpret_cast<WinScan*>(lp);
    if (scan->list.size() >= kMaxWindows) return FALSE;
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == scan->self) return TRUE;                      // WSM's own windows: the Mac apps themselves
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
    if (GetWindowTextLengthW(h) <= 0) return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd")) return TRUE;
    scan->list.push_back(h);
    return TRUE;
}

bool drive_shared(wchar_t letter, const std::vector<std::string>& drives) {
    const char d = static_cast<char>(std::towupper(letter));
    for (const auto& s : drives)
        if (!s.empty() && static_cast<char>(std::toupper(static_cast<unsigned char>(s[0]))) == d) return true;
    return false;
}

// The file or folder as Windows will really open it: links and junctions followed. Refuses anything
// that is not on a shared local drive, has the wrong kind, or (for a file) is a program or shortcut.
bool final_path(const companion::Decision& d, const std::vector<std::string>& drives, std::wstring& out, std::string& err) {
    const std::wstring w = widen(d.resolved);
    if (w.size() < 3 || w[1] != L':' || w[2] != L'\\') { err = "not a local path"; return false; }
    HANDLE f = CreateFileW(w.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = "no such file or folder"; return false; }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool have_info = GetFileInformationByHandle(f, &info) != 0;
    std::wstring buf(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(f, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(f);
    if (!have_info || n == 0 || n >= buf.size()) { err = "cannot resolve the path"; return false; }
    buf.resize(n);
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0) { err = "network paths are not opened"; return false; }
    if (buf.rfind(L"\\\\?\\", 0) == 0) buf = buf.substr(4);
    if (buf.size() < 3 || buf[1] != L':' || buf[2] != L'\\' || !drive_shared(buf[0], drives)) { err = "not on a shared drive"; return false; }
    const bool is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (d.kind == companion::Kind::Folder && !is_dir) { err = "not a folder"; return false; }
    if (d.kind == companion::Kind::File) {
        if (is_dir) { err = "not a file"; return false; }
        if (companion::executable_extension(narrow(buf))) { err = "file type not allowed"; return false; }
    }
    out = buf;
    return true;
}

bool shell_open(const wchar_t* verb, const std::wstring& target, std::string& err) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = verb;
    sei.lpFile = target.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei)) return true;
    err = "Windows could not open it (error " + std::to_string(GetLastError()) + ")";
    return false;
}
}  // namespace

std::vector<std::string> shared_drive_letters() {
    std::vector<std::string> d;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
        const UINT type = GetDriveTypeW(root);
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) d.push_back(std::string(1, static_cast<char>('A' + i)));
    }
    return d;
}

companion::Snapshot SnapshotBuilder::build(const HostFacts& facts, const std::string& share_root, int64_t now_ms) {
    ComScope com;
    companion::Snapshot s;

    // Start-menu apps (cached).
    if (apps_at_ms_ < 0 || now_ms - apps_at_ms_ >= kAppsCacheMs) {
        std::vector<App> apps;
        std::set<std::wstring> names;
        for (const auto* id : {&FOLDERID_Programs, &FOLDERID_CommonPrograms}) {
            const std::wstring root = known_folder(*id);
            if (root.empty()) continue;
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end && apps.size() < kMaxApps; it.increment(ec)) {
                const fs::path& p = it->path();
                if (lower(p.extension().wstring()) != L".lnk") continue;
                const std::wstring name = p.stem().wstring(), key = lower(name);
                if (name.empty() || skip_shortcut(key) || !names.insert(key).second) continue;
                App a;
                a.launch = narrow(p.wstring());
                a.name = narrow(name);
                a.id = companion::app_id_for(a.launch);
                a.target_lower = narrow(lower(shortcut_target(p.wstring())));
                apps.push_back(std::move(a));
            }
        }
        for_each_packaged_app([&](const std::string& aumid, const std::wstring& name) {
            if (apps.size() >= kMaxApps) return false;
            if (!companion::packaged_aumid_valid(aumid) || name.empty()) return true;
            const std::wstring key = lower(name);
            if (skip_shortcut(key) || !names.insert(key).second) return true;   // a shortcut of the same name wins
            App a;
            a.launch = aumid;
            a.name = narrow(name);
            a.id = companion::app_id_for(aumid);
            a.family = narrow(lower(widen(companion::package_family_of(aumid))));
            apps.push_back(std::move(a));
            return true;
        });
        std::sort(apps.begin(), apps.end(), [](const App& x, const App& y) { return x.name < y.name; });
        apps_ = std::move(apps);
        apps_at_ms_ = now_ms;
    }

    // Running programs -> app ids.
    std::map<std::string, std::string> exe_to_app, family_to_app;
    for (const auto& a : apps_) {
        if (!a.target_lower.empty()) exe_to_app.emplace(a.target_lower, a.id);
        if (!a.family.empty()) family_to_app.emplace(a.family, a.id);   // first app of a package
    }
    std::map<DWORD, std::string> pid_app;
    std::set<std::string> running;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof pe;
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (pe.th32ProcessID == 0 || (exe_to_app.empty() && family_to_app.empty())) continue;
            std::string family;
            const std::string img = narrow(lower(process_image(pe.th32ProcessID, family_to_app.empty() ? nullptr : &family)));
            std::string app;
            if (auto it = img.empty() ? exe_to_app.end() : exe_to_app.find(img); it != exe_to_app.end()) app = it->second;
            else if (auto f = family.empty() ? family_to_app.end() : family_to_app.find(family); f != family_to_app.end()) app = f->second;
            if (app.empty()) continue;
            pid_app[pe.th32ProcessID] = app;
            running.insert(app);
        }
        CloseHandle(snap);
    }
    for (const auto& a : apps_) s.apps.push_back({a.id, a.name, a.launch, running.count(a.id) > 0});

    // Open windows, front to back (EnumWindows order is the z-order).
    WinScan scan;
    scan.self = GetCurrentProcessId();
    EnumWindows(collect_window, reinterpret_cast<LPARAM>(&scan));
    for (HWND h : scan.list) {
        const int len = GetWindowTextLengthW(h);
        std::wstring title(static_cast<size_t>(len) + 1, L'\0');
        title.resize(static_cast<size_t>(GetWindowTextW(h, title.data(), len + 1)));
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        auto it = pid_app.find(pid);
        const uint64_t hv = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
        s.windows.push_back({companion::window_id_for(hv), it == pid_app.end() ? std::string() : it->second, narrow(title), hv});
    }

    // Folders, host facts.
    s.folders = companion::folders_for(narrow(known_folder(FOLDERID_Documents)), narrow(known_folder(FOLDERID_Downloads)),
                                       narrow(known_folder(FOLDERID_Desktop)), share_root);
    wchar_t host[256]{};
    DWORD hn = 256;
    if (GetComputerNameExW(ComputerNameDnsHostname, host, &hn)) s.host.name = narrow(std::wstring(host, hn));
    s.host.wsm_version = wsm::kWsmVersion;
    s.host.vm_state = facts.vm_state;
    s.host.cpus = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) s.host.ram_mb = static_cast<int>(ms.ullTotalPhys / (1024 * 1024));
    s.host.guest_cpus = facts.guest_cpus;
    s.host.guest_ram_mb = facts.guest_ram_mb;
    return s;
}

bool perform(const companion::Decision& d, const std::vector<std::string>& shared_drives, std::string& err) {
    if (!d.allowed) { err = "not allowed"; return false; }
    ComScope com;
    switch (d.kind) {
    case companion::Kind::App: {
        // d.resolved is a launch target this host listed itself (never a path from the Mac): a Store
        // app's AUMID or a Start-menu .lnk.
        if (companion::packaged_aumid_valid(d.resolved)) {
            IApplicationActivationManager* am = nullptr;
            HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&am));
            if (SUCCEEDED(hr)) {
                DWORD pid = 0;
                hr = am->ActivateApplication(widen(d.resolved).c_str(), nullptr, AO_NONE, &pid);
                am->Release();
            }
            if (SUCCEEDED(hr)) return true;
            char buf[16];
            std::snprintf(buf, sizeof buf, "%08lx", static_cast<unsigned long>(hr));
            err = std::string("the Store app did not start (0x") + buf + ")";
            return false;
        }
        const std::wstring lnk = widen(d.resolved);
        if (lnk.empty() || lower(fs::path(lnk).extension().wstring()) != L".lnk") { err = "not a shortcut"; return false; }
        return shell_open(L"open", lnk, err);
    }
    case companion::Kind::Window: {
        HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(d.hwnd));
        DWORD pid = 0;
        if (!IsWindow(h) || !IsWindowVisible(h)) { err = "the window is gone"; return false; }
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId()) { err = "not a Windows app window"; return false; }
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        // A background process may not take the foreground; SwitchToThisWindow is what Alt+Tab uses.
        if (!SetForegroundWindow(h) || GetForegroundWindow() != h) SwitchToThisWindow(h, TRUE);
        return true;
    }
    case companion::Kind::File:
    case companion::Kind::Folder: {
        std::wstring path;
        if (!final_path(d, shared_drives, path, err)) return false;
        return shell_open(d.kind == companion::Kind::Folder ? L"explore" : L"open", path, err);
    }
    case companion::Kind::Url: {
        if (lk::check_url(d.resolved) != lk::UrlCheck::Ok) { err = "url not allowed"; return false; }
        return shell_open(L"open", widen(d.resolved), err);
    }
    }
    err = "unknown kind";
    return false;
}

}  // namespace wsm::runtime::companion_host
