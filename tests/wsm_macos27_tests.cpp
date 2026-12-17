#include "wsm/macos27.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace wsm::runtime;

#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

int main() {
    // Real output from the test VM (2026-12-08), dry run then --apply.
    auto dry = parse_remove26_output(
        "WSM27-REMOVE26: VOLUME Data disk3s1 \"MacintoshHD - Data\" 94C4432F-A37B-4F2C-B169-604B81868D0A 48444 MB\n"
        "WSM27-REMOVE26: VOLUME System disk3s4 \"MacintoshHD\" 59BA0DCD-6963-45ED-94B6-9081951EBADC 12637 MB\n"
        "WSM27-REMOVE26: GROUP 94C4432F-A37B-4F2C-B169-604B81868D0A frees 61081 MB\n"
        "WSM27-REMOVE26: DRYRUN pass --apply to delete\n");
    CHECK(dry.ok && dry.dry_run && !dry.nothing && dry.frees_mb == 61081 && dry.volumes.size() == 2);

    auto done = parse_remove26_output(
        "WSM27-REMOVE26: VOLUME Data disk3s1 \"MacintoshHD - Data\" 94C4 48444 MB\r\n"
        "WSM27-REMOVE26: GROUP 94C4 frees 61081 MB\r\n"
        "WSM27-REMOVE26: RECOVERY kept 1409 MB\r\n"
        "WSM27-REMOVE26: RECOVERY restored\r\n"
        "WSM27-REMOVE26: DONE freed 61081 MB\r\n");
    CHECK(done.ok && !done.dry_run && done.recovery_kept && done.frees_mb == 61081 && done.error.empty());

    auto gone = parse_remove26_output("WSM27-REMOVE26: NOTHING macOS 26 is already gone\n");
    CHECK(gone.ok && gone.nothing);

    auto fail = parse_remove26_output("WSM27-REMOVE26: FAIL not running macOS 27 (found 26.7.3)\n");
    CHECK(!fail.ok && fail.error == "not running macOS 27 (found 26.7.3)");

    auto cut = parse_remove26_output("WSM27-REMOVE26: GROUP X frees 10 MB\n");   // the connection dropped mid-way
    CHECK(!cut.ok && !cut.error.empty());
    CHECK(!parse_remove26_output("zsh: command not found\n").ok);

    const std::string toml =
        "name = \"wsm-default\"\nopencore = \"top-level.qcow2\"\n\n[q35]\nopencore = \"opencore.qcow2\"\n"
        "opencore_format = \"qcow2\"\nfirmware_code = \"OVMF_CODE.fd\"\n\n[extra_env]\nX = \"1\"\n";
    CHECK(toml_opencore(toml) == "opencore.qcow2");
    const auto rec = set_toml_opencore(toml, kRecoveryOpenCore);
    CHECK(toml_opencore(rec) == "opencore-recovery.qcow2");
    CHECK(rec.find("opencore = \"top-level.qcow2\"") != std::string::npos);   // other tables untouched
    CHECK(rec.find("opencore_format = \"qcow2\"") != std::string::npos);
    CHECK(set_toml_opencore(rec, "opencore.qcow2") == toml);                   // and back, byte for byte
    CHECK(set_toml_opencore("[q35]\r\nopencore = \"a\"\r\n", "b") == "[q35]\r\nopencore = \"b\"\r\n");
    CHECK(set_toml_opencore("[gpu]\n", "b") == "[gpu]\n");                     // nothing to switch

    CHECK(is_macos27_or_later("27.2\n") && is_macos27_or_later("28.0") && !is_macos27_or_later("26.7.3") &&
          !is_macos27_or_later("") && !is_macos27_or_later("x27"));
    // Building 27 from 26: the steps' order and the script's lines.
    CHECK(build_step_index("preflight") == 0 && build_step_index("finish") == static_cast<int>(build_steps().size()) - 1);
    CHECK(build_step_index("laydown") > build_step_index("collections") && build_step_index("activate") < build_step_index("firstboot"));
    CHECK(build_step_index("nope") == -1);
    auto b = parse_build_output("x\nWSM27-BUILD: STARTED fetch\n", "fetch");
    CHECK(b.kind == BuildLine::Started);
    b = parse_build_output("WSM27-BUILD: OK sip REBOOT\r\n", "sip");
    CHECK(b.kind == BuildLine::Ok && b.reboot);
    b = parse_build_output("WSM27-BUILD: OK sip\n", "sip");
    CHECK(b.kind == BuildLine::Ok && !b.reboot);
    b = parse_build_output("WSM27-BUILD: RUNNING laydown copying system\nWSM27-BUILD: FAIL laydown exit 3: no space\n", "laydown");
    CHECK(b.kind == BuildLine::Fail && b.detail == "exit 3: no space");
    CHECK(parse_build_output("WSM27-BUILD: OK fetch\n", "stage").kind == BuildLine::None);   // another step's line
    CHECK(parse_build_output("WSM27-BUILD: MAYBE stage\n", "stage").kind == BuildLine::None);
    CHECK(work_disk_extra_args("D:\\WSM,x\\work.qcow2") ==
          "-drive 'file=D:/WSM,,x/work.qcow2,if=none,id=wsmwork,format=qcow2,cache=writeback' -device virtio-blk-pci,drive=wsmwork");
    const auto st = build_state_json("laydown", "failed", "SHA \"x\"\nline2");
    CHECK(build_state_field(st, "step") == "laydown" && build_state_field(st, "state") == "failed");
    CHECK(build_state_field(st, "error") == "SHA \"x\"\nline2" && build_state_field(st, "detail").empty());
    // runtime_is_macos27: 26's OpenCore kept for Recovery (the build's workdisk step on), or a 27 report.
    // Paths as WSM builds them, with backslashes (one file name on Linux, so each is removed by name).
    {
        namespace fs = std::filesystem;
        const std::string root = (fs::temp_directory_path() / "wsm-macos27-test").string(), vm = root + "\\vm";
        const std::string rec = vm + "\\" + kRecoveryOpenCore, rep = root + "\\runtime\\config\\macos27.json";
        std::error_code ec;
        fs::create_directories(root + "\\vm", ec);
        fs::create_directories(root + "\\runtime\\config", ec);
        fs::remove(rec, ec); fs::remove(rep, ec);
        CHECK(!runtime_is_macos27(root, vm));
        std::ofstream(rec) << "x";
        CHECK(runtime_is_macos27(root, vm));
        fs::remove(rec, ec);
        std::ofstream(rep) << "{\"checked\":true,\"macos27\":false}";
        CHECK(!runtime_is_macos27(root, vm));
        std::ofstream(rep) << "{\"checked\":true,\"macos27\":true}";
        CHECK(runtime_is_macos27(root, vm));
        fs::remove(rep, ec);
    }
    CHECK(macos27_wsmg_command("build fetch") == "[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" macos27 build fetch");
    std::cout << "ok\n";
    return 0;
}
