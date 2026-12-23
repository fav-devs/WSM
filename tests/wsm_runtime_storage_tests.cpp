#include "wsm/runtime_storage.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cstdlib>

int main() {
    // #273: a portable WSM on an exFAT drive. NTFS and ReFS are fine, an unknown format isn't judged.
    if (!wsm::runtime::drive_format_message("E:", "NTFS").empty() || !wsm::runtime::drive_format_message("D:", "ReFS").empty() ||
        !wsm::runtime::drive_format_message("D:", "").empty() ||
        wsm::runtime::drive_format_message("E:", "exFAT").find("E:, which is formatted exFAT") == std::string::npos) {
        std::cerr << "drive_format_message\n"; return 1;
    }
    if (!wsm::runtime::runtime_drive_problem(std::filesystem::current_path()).empty()) { std::cerr << "build folder isn't NTFS?\n"; return 1; }
    namespace fs = std::filesystem;
    const auto parent = fs::current_path();
    const auto base = parent / ("wsm-storage-test-" + std::to_string(GetCurrentProcessId()));
    const auto root = base / "app", target = base / "data with spaces";
    fs::create_directories(root);
    std::string error;
    if (!wsm::runtime::select_runtime_storage(root, target, error)) {
        std::cerr << error << '\n'; return 1;
    }
    const auto vms = root / "runtime/reims-ctl/vms";
    std::ofstream(vms / "disk-test.txt") << "preserve";
    std::ofstream(root / "runtime/reims-ctl/installers/download-test.txt") << "download";
    std::ofstream(root / "cache/tmp/temporary-test.txt") << "temporary";
    if (!fs::exists(target / "vms/disk-test.txt") || !fs::exists(target / "installers/download-test.txt") ||
        !fs::exists(target / "tmp/temporary-test.txt") || wsm::runtime::runtime_storage_path(root) != target) return 2;
    if (wsm::runtime::select_runtime_storage(root, base / "other", error)) return 3;
    if (!fs::exists(target / "vms/disk-test.txt")) return 4;
    const auto other_root = base / "existing-app";
    fs::create_directories(other_root / "runtime/reims-ctl/vms");
    std::ofstream(other_root / "runtime/reims-ctl/vms/existing.qcow2") << "untouched";
    if (wsm::runtime::select_runtime_storage(other_root, base / "refused", error)) return 5;
    if (!fs::exists(other_root / "runtime/reims-ctl/vms/existing.qcow2")) return 6;
    if (wsm::runtime::select_runtime_storage(base / "unsafe", base / "unsafe/cache/tmp/child", error)) return 7;
    // Exercise a genuinely different volume, rather than only two folders on the same drive.
    for (auto drive : {"D:\\", "E:\\"}) {
        std::error_code ec;
        if (!fs::exists(drive, ec) || fs::space(drive, ec).available < 59700000000ull || ec || fs::path(drive).root_name() == parent.root_name()) continue;
        const auto external = fs::path(drive) / ("WSM-Storage-Test-" + std::to_string(GetCurrentProcessId()));
        if (fs::exists(external)) return 10;
        const auto cross_root = base / "cross-volume";
        if (!wsm::runtime::select_runtime_storage(cross_root, external, error)) { std::cerr << error; return 11; }
        std::ofstream(cross_root / "runtime/reims-ctl/vms/cross-volume.txt") << "cross-volume";
        if (!fs::exists(external / "vms/cross-volume.txt")) return 12;
        for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
            if (!RemoveDirectoryW((cross_root / suffix).c_str())) return 13;
        if (external.parent_path() != fs::path(drive) || external.filename().string().rfind("WSM-Storage-Test-", 0) != 0) return 14;
        fs::remove_all(external);
        break;
    }
    // #148: the selected folder disappears (drive removed or reformatted). Startup must replace
    // the dangling links with local folders instead of crashing, and keep the old data alone.
    if (!wsm::runtime::repair_runtime_storage(root).empty()) return 15;   // healthy links stay
    const auto lost_root = base / "lost-app", lost = base / "lost-drive";
    if (!wsm::runtime::select_runtime_storage(lost_root, lost, error)) { std::cerr << error << '\n'; return 16; }
    fs::rename(lost, base / "lost-drive-elsewhere");
    fs::create_directories(lost);   // the drive is back, but read-only: simulate with a file in the way
    std::ofstream(lost / "vms") << "not a folder";
    const auto notice = wsm::runtime::repair_runtime_storage(lost_root);
    if (notice.empty()) return 17;
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"}) {
        const auto attrs = GetFileAttributesW((lost_root / suffix).c_str());
        // installers/tmp were made again in the returned folder, vms couldn't be: a local folder.
        if (attrs == INVALID_FILE_ATTRIBUTES || !fs::is_directory(lost_root / suffix)) return 18;
    }
    if (GetFileAttributesW((lost_root / "runtime/reims-ctl/vms").c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) return 19;
    if (fs::exists(lost_root / "runtime/config/storage-path.txt")) return 20;
    if (!fs::exists(base / "lost-drive-elsewhere")) return 21;
    // Back to the default location: refused while a runtime's files are there, done when empty.
    if (wsm::runtime::reset_runtime_storage(root, error)) return 22;
    if (!fs::exists(target / "vms/disk-test.txt")) return 23;
    if (!wsm::runtime::reset_runtime_storage(lost_root, error)) { std::cerr << error << '\n'; return 24; }
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
        if (GetFileAttributesW((lost_root / suffix).c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) return 25;
    // The drive holding macOS isn't connected (an unplugged SSD): the link stays, so macOS is back as
    // soon as the drive is, and nothing that reads through it throws.
    {
        wchar_t missing = 0;
        for (wchar_t d = L'Z'; d >= L'H' && !missing; --d) {
            const wchar_t r[] = {d, L':', L'\\', 0};
            if (GetDriveTypeW(r) == DRIVE_NO_ROOT_DIR) missing = d;
        }
        if (missing) {
            const auto away_root = base / "unplugged-app";
            const auto vms_link = away_root / "runtime/reims-ctl/vms";
            fs::create_directories(vms_link.parent_path());
            // A drive letter that exists only while the link is made: unplugging, in effect.
            const auto stand_in = base / "stand-in-drive";
            fs::create_directories(stand_in / "WSM/vms");
            const std::wstring letter = std::wstring(1, missing) + L":";
            const std::wstring map = L"subst " + letter + L" \"" + stand_in.wstring() + L"\"";
            const std::wstring link = L"cmd /c mklink /J \"" + vms_link.wstring() + L"\" " + letter + L"\\WSM\\vms >nul";
            const std::wstring unmap = L"subst " + letter + L" /d";
            if (_wsystem(map.c_str()) != 0) return 26;
            const int linked = _wsystem(link.c_str());
            _wsystem(unmap.c_str());
            if (linked != 0) return 41;
            const auto away = wsm::runtime::repair_runtime_storage(away_root);
            if (away.find("isn't connected") == std::string::npos) { std::cerr << away << '\n'; return 27; }
            if (!(GetFileAttributesW(vms_link.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return 28;
            std::error_code ec;
            if (fs::exists(vms_link / "wsm-default/vm.toml", ec)) return 29;
            try { (void)fs::exists(vms_link / "wsm-default/vm.toml"); } catch (...) { return 30; }
            if (!RemoveDirectoryW(vms_link.c_str())) return 31;
        }
    }
    // #235: open a runtime made by another WSM (a whole WSM folder with its key), then refuse a second one.
    {
        const auto old_wsm = base / "old-wsm";
        const auto vm = old_wsm / "runtime/reims-ctl/vms/wsm-default";
        fs::create_directories(vm);
        fs::create_directories(old_wsm / "runtime/config/guest");
        std::ofstream(vm / "vm.toml") << "name = \"wsm-default\"\nprofile = \"q35-x86_64\"\ndisk = \"disk.qcow2\"\n[q35]\nopencore = \"opencore.qcow2\"\n";
        std::ofstream(vm / "opencore.qcow2") << "oc";
        { std::ofstream(vm / "disk.qcow2") << "qcow"; }
        fs::resize_file(vm / "disk.qcow2", 2100000000ull);
        std::ofstream(old_wsm / "runtime/config/guest/id_ed25519") << "old key";
        const auto new_wsm = base / "new-wsm";
        fs::create_directories(new_wsm);
        std::string opened;
        if (wsm::runtime::open_existing_runtime(new_wsm, base / "nothing-here", error, opened)) return 32;
        fs::create_directories(base / "nothing-here");
        if (wsm::runtime::open_existing_runtime(new_wsm, base / "nothing-here", error, opened)) return 33;
        if (!wsm::runtime::open_existing_runtime(new_wsm, old_wsm, error, opened)) { std::cerr << error << '\n'; return 34; }
        if (!fs::exists(new_wsm / "runtime/reims-ctl/vms/wsm-default/vm.toml")) return 35;
        if (!fs::exists(new_wsm / "runtime/config/runtime-ready.json")) return 36;
        std::ifstream key(new_wsm / "runtime/config/guest/id_ed25519"); std::string k; std::getline(key, k);
        if (k != "old key") return 37;
        if (wsm::runtime::open_existing_runtime(new_wsm, old_wsm, error, opened)) return 38;   // already has one
        if (!fs::exists(vm / "disk.qcow2")) return 39;                                       // nothing moved
        if (!RemoveDirectoryW((new_wsm / "runtime/reims-ctl/vms").c_str())) return 40;
    }
    // Delete the test junctions themselves before recursively cleaning this verified unique test directory.
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
        if (!RemoveDirectoryW((root / suffix).c_str())) return 8;
    if (base.parent_path() != parent || base.filename().string().rfind("wsm-storage-test-", 0) != 0) return 9;
    fs::remove_all(base);
    std::cout << "PASS: VM, installer and temporary files redirected; existing runtime and unsafe targets protected\n";
}
