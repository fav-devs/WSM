#include "wsm/shell_integration.hpp"
#include "wsm/icon_builder.hpp"
#include "wsm/paths.hpp"

#include <windows.h>
#include <shlobj.h>
#include <objbase.h>
#include <wrl/client.h>
#include <propkey.h>
#include <propvarutil.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "propsys.lib")

namespace wsm::runtime {

namespace {

uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

bool set_hkcu_string(const std::string& subkey, const std::string& val_name, const std::string& data) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = RegSetValueExA(hKey, val_name.empty() ? nullptr : val_name.c_str(), 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(data.c_str()),
                             static_cast<DWORD>(data.size() + 1));
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}

} // namespace

bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path) {
    std::ifstream f(icns_path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < 8 || std::memcmp(data.data(), "icns", 4) != 0) return false;

    // Take the biggest PNG-bearing chunk (ic10 1024, ic14 512@2x, ic09 512, ic13 256@2x, ic08 256 ...):
    // the multi-resolution ico is downscaled from it. Rank is by the PNG's own pixel width.
    const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::string best_png;
    uint32_t best_w = 0;

    size_t pos = 8;
    while (pos + 8 <= data.size()) {
        uint32_t len = read_be32(data.data() + pos + 4);
        if (len < 8 || pos + len > data.size()) break;
        size_t payload_len = len - 8;
        const uint8_t* payload = data.data() + pos + 8;
        if (payload_len > 24 && std::memcmp(payload, png_sig, 8) == 0) {
            uint32_t w = read_be32(payload + 16);   // IHDR width
            if (w > best_w) {
                best_w = w;
                best_png.assign(reinterpret_cast<const char*>(payload), payload_len);
            }
        }
        pos += len;
    }
    if (best_png.empty()) return false;

    IconImage master;
    std::string ico;
    if (!decode_png(best_png, master) || !build_ico(master, ico)) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(ico_out_path).parent_path(), ec);
    // Written next to it and renamed: WSM's window asks for icons while they are being made,
    // and a half-written .ico was served as a broken image.
    const std::string tmp_path = ico_out_path + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(ico.data(), static_cast<std::streamsize>(ico.size()));
        if (!out.good()) { out.close(); std::filesystem::remove(tmp_path, ec); return false; }
    }
    std::filesystem::rename(tmp_path, ico_out_path, ec);
    if (ec) { std::filesystem::remove(tmp_path, ec); return false; }
    return true;
}

namespace {

std::wstring launcher_exe_path() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return (std::filesystem::path(buf).parent_path() / L"wsmlaunch.exe").wstring();
}

// Windows forbids these in file names; a Mac app name can contain them (e.g. "Foo: Bar").
std::wstring safe_file_name(const std::string& name) {
    std::wstring w = utf8_to_wide(name);
    for (auto& c : w) if (wcschr(L"<>:\"/\\|?*", c) || c < 32) c = L' ';
    while (!w.empty() && (w.back() == L' ' || w.back() == L'.')) w.pop_back();
    return w.empty() ? L"Mac app" : w;
}

std::filesystem::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

bool write_link(const std::filesystem::path& lnk, const std::string& app_name, const std::string& bundle_id,
                const std::string& ico_path) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    std::wstring exe = launcher_exe_path();
    link->SetPath(exe.c_str());
    link->SetWorkingDirectory(std::filesystem::path(exe).parent_path().wstring().c_str());
    link->SetArguments(utf8_to_wide("\"" + bundle_id + "\"").c_str());
    link->SetDescription(utf8_to_wide(app_name).c_str());
    if (!ico_path.empty() && std::filesystem::exists(ico_path)) link->SetIconLocation(utf8_to_wide(ico_path).c_str(), 0);
    // Each Mac app gets its own taskbar identity, so it groups and pins as itself, not as WSM.
    Microsoft::WRL::ComPtr<IPropertyStore> props;
    if (SUCCEEDED(link.As(&props))) {
        PROPVARIANT pv;
        std::wstring aumid = utf8_to_wide("WSM.App." + bundle_id);
        if (SUCCEEDED(InitPropVariantFromString(aumid.c_str(), &pv))) {
            props->SetValue(PKEY_AppUserModel_ID, pv);
            PropVariantClear(&pv);
            props->Commit();
        }
    }
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    return SUCCEEDED(link.As(&persist)) && SUCCEEDED(persist->Save(lnk.wstring().c_str(), TRUE));
}

// Never overwrite or remove a Windows shortcut belonging to another application.
bool is_our_link(const std::filesystem::path& lnk, const std::string& bundle_id) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    if (FAILED(link.As(&persist)) || FAILED(persist->Load(lnk.c_str(), STGM_READ))) return false;
    wchar_t target[32768]{}, args[4096]{};
    if (FAILED(link->GetPath(target, static_cast<int>(std::size(target)), nullptr, SLGP_RAWPATH)) ||
        FAILED(link->GetArguments(args, static_cast<int>(std::size(args))))) return false;
    const std::wstring expected_args = L"\"" + utf8_to_wide(bundle_id) + L"\"";
    return _wcsicmp(target, launcher_exe_path().c_str()) == 0 && args == expected_args;
}

bool link_available(const std::filesystem::path& lnk, const std::string& bundle_id) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(lnk, ec);
    return !ec && (!exists || is_our_link(lnk, bundle_id));
}

std::wstring shortcut_name(const std::string& app_name, unsigned int variant) {
    std::wstring name = safe_file_name(app_name);
    if (variant == 1) name += L" (macOS)";
    else if (variant > 1) name += L" (macOS " + std::to_wstring(variant) + L")";
    return name + L".lnk";
}

template <typename F> void on_sta(F&& f) {
    // COM shell objects need an STA; wsmd's request thread may be MTA.
    std::thread t([&] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        f();
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    t.join();
}

} // namespace

// Explicit directories also let automated tests check collision handling without touching a
// person's actual Desktop or Start menu.
bool create_app_shortcuts_in(const std::string& app_name, const std::string& bundle_id,
                             const std::string& ico_path, const std::filesystem::path& programs,
                             const std::filesystem::path& desktop, std::string& out_lnk_path) {
    bool ok = false;
    on_sta([&] {
        if (programs.empty() || desktop.empty()) return;
        for (unsigned int variant = 0; variant < 100; ++variant) {
            const auto file = shortcut_name(app_name, variant);
            const auto start = programs / file, desk = desktop / file;
            if (!link_available(start, bundle_id) || !link_available(desk, bundle_id)) continue;
            const bool start_ok = write_link(start, app_name, bundle_id, ico_path);
            const bool desk_ok = write_link(desk, app_name, bundle_id, ico_path);
            ok = start_ok && desk_ok;
            if (start_ok) out_lnk_path = wide_to_utf8(start.wstring());
            break;
        }
    });
    return ok;
}

bool start_menu_folder_enabled() {
    std::error_code ec;
    return std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\config\\start-menu-folder", ec);
}

bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path) {
    // Installed Mac apps appear exactly like Windows apps: their own entry at the top level of the
    // Start menu and an icon on the Desktop, both with the app's real icon. Settings can group
    // them in a "WSM Apps" folder instead (#183).
    auto programs = known_folder(FOLDERID_Programs);
    const auto desktop = known_folder(FOLDERID_Desktop);
    if (!programs.empty() && start_menu_folder_enabled()) {
        programs /= kStartMenuFolder;
        std::error_code ec;
        std::filesystem::create_directories(programs, ec);
    }
    bool ok = create_app_shortcuts_in(app_name, bundle_id, ico_path, programs, desktop, out_lnk_path);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}


// "macOS (full session)": one Start menu entry (no Desktop icon) that runs wsmlaunch.exe --full-session.
static const wchar_t* kFullSessionLink = L"macOS (full session).lnk";
bool create_full_session_shortcut(const std::string& ico_path, std::string& out_lnk_path) {
    bool ok = false;
    on_sta([&] {
        const auto programs = known_folder(FOLDERID_Programs);
        if (programs.empty()) return;
        const auto lnk = programs / kFullSessionLink;
        if (!link_available(lnk, "--full-session")) return;     // never overwrite someone else's shortcut
        ok = write_link(lnk, "macOS (full session)", "--full-session", ico_path);
        if (ok) out_lnk_path = wide_to_utf8(lnk.wstring());
    });
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}
bool full_session_shortcut_exists() {
    bool exists = false;
    on_sta([&] {
        const auto programs = known_folder(FOLDERID_Programs);
        std::error_code ec;
        exists = !programs.empty() && std::filesystem::exists(programs / kFullSessionLink, ec) && is_our_link(programs / kFullSessionLink, "--full-session");
    });
    return exists;
}
void remove_full_session_shortcut() {
    on_sta([&] {
        const auto programs = known_folder(FOLDERID_Programs);
        std::error_code ec;
        if (!programs.empty() && is_our_link(programs / kFullSessionLink, "--full-session")) std::filesystem::remove(programs / kFullSessionLink, ec);
    });
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id) {
    on_sta([&] {
        const auto programs = known_folder(FOLDERID_Programs), desktop = known_folder(FOLDERID_Desktop);
        if (programs.empty() || desktop.empty()) return;
        for (unsigned int variant = 0; variant < 100; ++variant) {
            const auto file = shortcut_name(app_name, variant);
            for (const auto& p : {programs / file, desktop / file, programs / kStartMenuFolder / file}) {
                std::error_code ec;
                if (std::filesystem::exists(p, ec) && !ec && is_our_link(p, bundle_id)) std::filesystem::remove(p, ec);
            }
        }
        // The folder goes once its last app does (an empty folder stays out of the Start menu).
        std::error_code ec;
        if (std::filesystem::is_empty(programs / kStartMenuFolder, ec) && !ec) std::filesystem::remove(programs / kStartMenuFolder, ec);
    });
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err) {
    struct Assoc { const char* ext; const char* prog_id; const char* desc; };
    const Assoc list[] = {
        {".dmg", "WSM.MacDiskImage", "macOS Disk Image (WSM)"},
        {".pkg", "WSM.MacPackage",   "macOS Installer Package (WSM)"},
        {".app", "WSM.MacAppBundle", "macOS Application Bundle (WSM)"},
    };

    for (const auto& a : list) {
        if (!set_hkcu_string(std::string("Software\\Classes\\") + a.ext, "", a.prog_id) ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id, "", a.desc) ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id + "\\shell\\open\\command",
                             "", "\"" + wsm_exe_path + "\" --install \"%1\"") ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id + "\\DefaultIcon", "", "\"" + wsm_exe_path + "\",0")) {
            err = std::string("Failed to write HKCU shell association for ") + a.ext;
            return false;
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

} // namespace wsm::runtime
