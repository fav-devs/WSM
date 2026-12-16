#pragma once
#include <filesystem>
#include <string>

namespace wsmfs {
// Registers `root` as a per-user Cloud Files sync root named "WSM Mac" (navigation pane entry) using the
// WinRT StorageProviderSyncRootManager, falling back to CfRegisterSyncRoot. Needs neither admin rights
// nor package identity. `id` receives the sync-root id for unregister_sync_root().
bool register_sync_root(const std::filesystem::path& root, const std::filesystem::path& icon,
                        const std::wstring& display_name, std::wstring& id, std::wstring& err);
void unregister_sync_root(const std::filesystem::path& root, const std::wstring& id);
}
