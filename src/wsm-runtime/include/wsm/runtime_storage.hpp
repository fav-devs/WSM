#pragma once
#include <filesystem>
#include <string>

namespace wsm::runtime {
// Select storage before any VM or download exists. Existing data is never moved or deleted.
bool select_runtime_storage(const std::filesystem::path& root,
                            const std::filesystem::path& destination, std::string& error);
std::filesystem::path runtime_storage_path(const std::filesystem::path& root);
// At startup, before anything touches them: a storage link whose folder is gone (the drive was
// removed, reformatted or never kept the folders: #148) has its folder made again, or, where
// that fails, is replaced by an empty local folder and the location goes back to the default.
// Returns what to tell the user ("" when nothing was wrong).
std::string repair_runtime_storage(const std::filesystem::path& root);
// Back to the default location while no runtime or download exists there. Removes only the
// links, never what they point to.
bool reset_runtime_storage(const std::filesystem::path& root, std::string& error);
// Setup > "Open an existing runtime…" (#235): use a macOS runtime made by WSM before (moved from another
// PC or drive, or a backup) instead of installing again. `picked` may be the runtime folder itself
// (wsm-default, with vm.toml), the folder holding it, a storage location (WSM-Runtime) or a whole WSM
// folder. Checks the runtime's definition, disk, firmware and SSH key, links it in like a storage
// location, copies its SSH key when it has its own, and marks it ready. Nothing is moved or deleted.
bool open_existing_runtime(const std::filesystem::path& root, const std::filesystem::path& picked,
                           std::string& error, std::string& opened);
}
