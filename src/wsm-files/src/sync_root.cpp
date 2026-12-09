#include "sync_root.hpp"
#include <windows.h>
#include <winternl.h>
#include <cfapi.h>
#include <sddl.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Provider.h>

namespace wsmfs {
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Provider;

std::wstring current_sid_for_cli();
static std::wstring current_sid() {
    HANDLE t = nullptr; std::wstring r;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return r;
    BYTE buf[256]; DWORD n = 0;
    if (GetTokenInformation(t, TokenUser, buf, sizeof buf, &n)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, &s)) { r = s; LocalFree(s); }
    }
    CloseHandle(t);
    return r;
}

std::wstring current_sid_for_cli() { return current_sid(); }

bool register_sync_root(const std::filesystem::path& root, const std::filesystem::path& icon,
                        const std::wstring& display_name, std::wstring& id, std::wstring& err) {
    id = L"WSM!" + current_sid() + L"!Mac";
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {}
    try {
        StorageProviderSyncRootInfo info;
        info.Id(id);
        info.Path(StorageFolder::GetFolderFromPathAsync(root.wstring()).get());
        info.DisplayNameResource(display_name);
        std::error_code ec;
        info.IconResource(std::filesystem::exists(icon, ec) ? icon.wstring() + L",0" : L"%SystemRoot%\\System32\\imageres.dll,-1024");
        info.HydrationPolicy(StorageProviderHydrationPolicy::Progressive);
        info.HydrationPolicyModifier(StorageProviderHydrationPolicyModifier::None);
        info.PopulationPolicy(StorageProviderPopulationPolicy::Full);
        info.InSyncPolicy(StorageProviderInSyncPolicy::FileLastWriteTime | StorageProviderInSyncPolicy::DirectoryLastWriteTime);
        info.Version(L"0.1");
        info.ShowSiblingsAsGroup(false);
        info.HardlinkPolicy(StorageProviderHardlinkPolicy::None);
        StorageProviderSyncRootManager::Register(info);
        return true;
    } catch (winrt::hresult_error const& e) {
        err = L"WinRT StorageProviderSyncRootManager: " + std::wstring(e.message().c_str()) + L" (0x" + std::to_wstring(unsigned(e.code().value)) + L")";
    }
    // Fallback: plain registration (works, but no navigation-pane entry).
    CF_SYNC_REGISTRATION reg{}; reg.StructSize = sizeof reg;
    reg.ProviderName = L"WSM"; reg.ProviderVersion = L"0.1";
    static const wchar_t ident[] = L"wsmfs"; reg.SyncRootIdentity = ident; reg.SyncRootIdentityLength = sizeof ident;
    CF_SYNC_POLICIES pol{}; pol.StructSize = sizeof pol;
    pol.Hydration.Primary = CF_HYDRATION_POLICY_PROGRESSIVE; pol.Population.Primary = CF_POPULATION_POLICY_FULL;
    pol.InSync = CF_INSYNC_POLICY_TRACK_FILE_LAST_WRITE_TIME | CF_INSYNC_POLICY_TRACK_DIRECTORY_LAST_WRITE_TIME;
    pol.HardLink = CF_HARDLINK_POLICY_NONE;
    HRESULT hr = CfRegisterSyncRoot(root.c_str(), &reg, &pol, CF_REGISTER_FLAG_UPDATE);
    if (FAILED(hr)) { err += L" / CfRegisterSyncRoot failed 0x" + std::to_wstring(unsigned(hr)); return false; }
    id.clear();
    return true;
}

void unregister_sync_root(const std::filesystem::path& root, const std::wstring& id) {
    try { if (!id.empty()) StorageProviderSyncRootManager::Unregister(id); } catch (...) {}
    CfUnregisterSyncRoot(root.c_str());   // harmless if already gone
}
}  // namespace wsmfs

namespace wsmfs {}
void unregister_sync_root_by_root(const std::filesystem::path& root) {
    wsmfs::unregister_sync_root(root, L"WSM!" + wsmfs::current_sid_for_cli() + L"!Mac");
}
