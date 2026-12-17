#pragma once
#include <string>

namespace wsm::runtime {

// Extracts the highest-resolution PNG chunk (ic10/ic09/ic08/ic07) from an Apple .icns file
// and writes a valid Windows .ico file (PNG-in-ICO format supported since Windows Vista).
bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path);

// Adds an installed Mac app to the Start menu (top level) and the Desktop with its own icon and
// taskbar identity. The shortcuts run wsmlaunch.exe <bundle_id>, which wakes the runtime if needed.
bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path);

// Settings > "Group Mac apps in a Start menu folder" (#183): runtime\config\start-menu-folder
// puts new shortcuts in Programs\WSM Apps instead of the top level.
inline constexpr const wchar_t* kStartMenuFolder = L"WSM Apps";
bool start_menu_folder_enabled();

// Registers HKCU\Software\Classes file associations for .dmg, .pkg, and .app
// so double-clicking them in Windows Explorer invokes `wsm.exe open "%1"` (no admin required).
// Removes the Start menu and Desktop shortcuts of an app.
void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id);

bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err);

// Start menu entry "macOS (full session)" (docs/full-session.md): wsmlaunch.exe --full-session.
bool create_full_session_shortcut(const std::string& ico_path, std::string& out_lnk_path);
bool full_session_shortcut_exists();
void remove_full_session_shortcut();

} // namespace wsm::runtime
