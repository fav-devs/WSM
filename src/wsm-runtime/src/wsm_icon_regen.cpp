// wsm_icon_regen: rebuilds %LOCALAPPDATA%\Programs\WSM\runtime\apps\icons from the guest's
// full-size icons (migration for apps installed before multi-resolution icons existed).
//
//   wsm_icon_regen [--icons <dir>] [--ssh <alias>] [--script wsm-icon-masters.sh] [--masters <dir of <bundle id>.png>] [--dry-run]
//
// 1. Backs the current icons folder up to a sibling (icons.bak-<timestamp>).
// 2. Unless --masters is given, runs wsm-icon-masters.sh in the guest over ssh and copies the
//    1024 px (or largest available) icon of each app back with scp.
// 3. For every app that already has <id>.ico, writes the new multi-resolution <id>.ico and keeps
//    the master as <id>.png. Apps whose master could not be fetched keep their old files.
// Nothing in the guest is restarted; the VM only needs to answer ssh.
#include "wsm/icon_builder.hpp"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using namespace wsm::runtime;

namespace {

int run(const std::string& cmd) {
    std::cout << "> " << cmd << "\n";
    return std::system(("\"" + cmd + "\"").c_str());
}

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

} // namespace

int main(int argc, char** argv) {
    std::string icons, ssh = "wsm", masters, script_arg;
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--icons" && i + 1 < argc) icons = argv[++i];
        else if (a == "--ssh" && i + 1 < argc) ssh = argv[++i];
        else if (a == "--script" && i + 1 < argc) script_arg = argv[++i];
        else if (a == "--masters" && i + 1 < argc) masters = argv[++i];
        else if (a == "--dry-run") dry = true;
        else { std::cerr << "unknown argument " << a << "\n"; return 2; }
    }
    if (icons.empty()) {
        const char* la = std::getenv("LOCALAPPDATA");
        if (!la) { std::cerr << "LOCALAPPDATA not set\n"; return 2; }
        icons = std::string(la) + R"(\Programs\WSM\runtime\apps\icons)";
    }
    std::error_code ec;
    if (!fs::is_directory(icons, ec)) { std::cerr << "no such folder: " << icons << "\n"; return 2; }

    // 1. backup
    auto stamp = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    fs::path backup = fs::path(icons).parent_path() / ("icons.bak-" + std::to_string(stamp));
    if (!dry) {
        fs::copy(icons, backup, fs::copy_options::recursive, ec);
        if (ec) { std::cerr << "backup failed: " << ec.message() << "\n"; return 1; }
    }
    std::cout << "backup: " << backup.string() << "\n";

    // 2. masters
    fs::path staging;
    if (masters.empty()) {
        staging = fs::temp_directory_path() / ("wsm-icon-masters-" + std::to_string(stamp));
        fs::create_directories(staging, ec);
        const fs::path script = fs::path(argv[0]).parent_path() / "wsm-icon-masters.sh";
        fs::path script_src = fs::exists(script) ? script : fs::path(icons).parent_path().parent_path().parent_path() / "src" / "wsm-guest" / "agent" / "wsm-icon-masters.sh";
        if (!fs::exists(script_src)) { std::cerr << "wsm-icon-masters.sh not found next to the tool\n"; return 1; }
        if (run("scp -q \"" + script_src.string() + "\" " + ssh + ":Library/Caches/WSM/wsm-icon-masters.sh") != 0) return 1;
        if (run("ssh " + ssh + " \"rm -rf ~/Library/Caches/WSM/masters; tr -d '\r' < ~/Library/Caches/WSM/wsm-icon-masters.sh > ~/Library/Caches/WSM/wsm-icon-masters.run && zsh ~/Library/Caches/WSM/wsm-icon-masters.run ~/Library/Caches/WSM/masters\"") != 0) return 1;
        if (run("scp -q -r " + ssh + ":Library/Caches/WSM/masters/. \"" + staging.string() + "\"") != 0) return 1;
    } else staging = masters;

    // 3. rebuild
    int ok = 0, kept = 0;
    for (const auto& e : fs::directory_iterator(icons, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".ico") continue;
        const std::string id = e.path().stem().string();
        const fs::path master = staging / (id + ".png");
        if (!fs::exists(master)) { std::cout << "  keep  " << id << " (no master from the guest)\n"; ++kept; continue; }
        IconImage im;
        if (!decode_png(read_all(master), im)) { std::cout << "  keep  " << id << " (master unreadable)\n"; ++kept; continue; }
        if (dry) { std::cout << "  would " << id << " from " << im.w << "px\n"; continue; }
        if (!master_png_to_ico(master.string(), e.path().string())) { std::cout << "  FAIL  " << id << "\n"; ++kept; continue; }
        fs::copy_file(master, fs::path(icons) / (id + ".png"), fs::copy_options::overwrite_existing, ec);
        std::cout << "  ok    " << id << "  master " << im.w << "x" << im.h << " -> "
                  << ico_entry_sizes(read_all(e.path())).size() << " sizes\n";
        ++ok;
    }
    std::cout << ok << " rebuilt, " << kept << " unchanged. Backup in " << backup.string() << "\n"
              << "Refresh: re-create shortcuts (or restart WSM) and clear the taskbar icon cache (ie4uinit -show).\n";
    return 0;
}
