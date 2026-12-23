#include "wsm/macos27.hpp"
#include "wsm/macos27_cli.hpp"
#include "wsm/opencore_switch.hpp"
#include <filesystem>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#define GetCurrentProcessId getpid
#endif
#include <iostream>
#include <map>
#include <sstream>

using namespace wsm::runtime;

#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

namespace fs = std::filesystem;
static void put(const std::string& p, const std::string& t) { std::ofstream(p, std::ios::binary | std::ios::trunc) << t; }
static std::string get(const std::string& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); }

// Going back to 26 and returning, with reims-ctl changing the image in between.
static int switch_tests() {
    const fs::path base = fs::temp_directory_path() / ("wsm-oc-switch-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(base); fs::create_directories(base);
    const std::string d = base.string(), toml = d + "\\vm.toml";
    auto with = [](const std::string& f, const std::string& fmt) {
        return "name = \"x\"\n[q35]\nopencore = \"" + f + "\"\nopencore_format = \"" + fmt + "\"\nfirmware_code = \"F\"\n[gpu]\nopencore = \"no\"\n"; };
    std::string err;

    put(toml, with("opencore.img", "raw")); put(d + "\\opencore.img", "27");
    CHECK(!switch_opencore(d, true, err) && !err.empty());            // no 26 image: nothing changes
    CHECK(get(toml) == with("opencore.img", "raw") && get(d + "\\opencore.img") == "27");

    put(d + "\\" + kRecoveryOpenCore, "26");
    CHECK(!macos26_active(d) && switch_opencore(d, true, err) && macos26_active(d));
    CHECK(get(toml) == with("opencore-26.qcow2", "qcow2") && get(d + "\\opencore-26.qcow2") == "26");
    CHECK(get(d + "\\opencore-27.img") == "27" && !fs::exists(d + "\\opencore.img"));   // reims-ctl refuses a stray one
    CHECK(get(d + "\\" + kRecoveryOpenCore) == "26" && switch_opencore(d, true, err));     // already there

    // reims-ctl merges drivers into a raw image of its own while 26 runs.
    put(d + "\\opencore.img", "26+gpu"); put(toml, with("opencore.img", "raw"));
    CHECK(macos26_active(d) && switch_opencore(d, false, err) && !macos26_active(d));
    CHECK(get(toml) == with("opencore-27.img", "raw") && get(d + "\\opencore-26.img") == "26+gpu" && !fs::exists(d + "\\opencore.img"));
    CHECK(switch_opencore(d, true, err) && get(toml) == with("opencore-26.img", "raw"));   // the newer one

    // 27 renewed whole, as qcow2: the older raw copy must not win.
    CHECK(switch_opencore(d, false, err));
    put(d + "\\opencore.qcow2", "27new"); put(toml, with("opencore.qcow2", "qcow2"));
    CHECK(!macos26_active(d) && switch_opencore(d, true, err) && switch_opencore(d, false, err));
    CHECK(get(toml) == with("opencore-27.qcow2", "qcow2") && get(d + "\\opencore-27.qcow2") == "27new");

    put(toml, "[q35]\nopencore = \"opencore-27.qcow2\"\n");          // no format line: refuse, change nothing
    CHECK(!switch_opencore(d, true, err) && toml_opencore(get(toml)) == "opencore-27.qcow2");
    CHECK(toml_with_opencore("[q35]\r\nopencore = \"a.qcow2\"\r\nopencore_format = \"qcow2\"\r\n", "b.img") ==
          "[q35]\r\nopencore = \"b.img\"\r\nopencore_format = \"raw\"\r\n");
    fs::remove_all(base);

    auto a = parse_apps_output("WSM27-APPS: RUNNING Discord (2 of 9)\r\n");
    CHECK(a.kind == AppsReport::Running && a.detail == "Discord (2 of 9)");
    a = parse_apps_output("x\nWSM27-APPS: DONE 12|Xcode, Big App|\n");
    CHECK(a.kind == AppsReport::Done && a.brought == 12 && a.no_room == "Xcode, Big App" && a.failed.empty());
    a = parse_apps_output("WSM27-APPS: FAIL macOS 26's disk wasn't found\n");
    CHECK(a.kind == AppsReport::Fail && a.detail == "macOS 26's disk wasn't found");
    CHECK(parse_apps_output("bash: no such file\n").kind == AppsReport::None);
    return 0;
}

int main() {
    if (const int rc = switch_tests()) return rc;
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
    // wsm macos27 (macos27_cli.hpp) against a fake wsmd.
    {
        namespace c = macos27_cli;
        std::map<std::string, std::pair<int, std::string>> answers;
        std::vector<std::string> calls;
        const c::DaemonCall call = [&](const std::string& m, const std::string& p, const std::string& b, std::string& out) {
            calls.push_back(m + " " + p + (b.empty() ? "" : " " + b));
            auto it = answers.find(m + " " + p);
            if (it == answers.end()) return 0;
            out = it->second.second;
            return it->second.first;
        };
        const c::Sleep nosleep = [](int) {};
        std::ostringstream out, err;
        auto run = [&](std::vector<std::string> a, int polls = -1) { out.str(""); err.str(""); calls.clear(); return c::macos27_command(a, call, out, err, nosleep, polls); };

        CHECK(run({}) == 4 && err.str().find("wsmd is not running") != std::string::npos);
        answers["GET /api/macos27/build"] = {200, "{\"busy\":false,\"step\":\"\",\"index\":-1,\"count\":14,\"label\":\"\",\"state\":\"\",\"error\":\"\",\"detail\":\"\"}"};
        CHECK(run({"status"}) == 0 && out.str().find("has not been built") != std::string::npos);
        answers["GET /api/macos27/build"] = {200, "{\"busy\":true,\"step\":\"collections\",\"index\":5,\"count\":14,\"label\":\"Building macOS 27's kernel files\",\"state\":\"running\",\"error\":\"\",\"detail\":\"kmutil: 3 of 4\"}"};
        CHECK(run({}) == 0);
        CHECK(out.str() == "Building macOS 27, step 6 of 14: Building macOS 27's kernel files (35% of the steps done).\n  kmutil: 3 of 4\n");
        CHECK(run({"--json"}) == 0 && out.str().find("\"step\":\"collections\"") != std::string::npos);
        CHECK(run({"watch"}, 3) == 0 && calls.size() == 3 && out.str().find("step 6 of 14") != std::string::npos);
        answers["GET /api/macos27/build"] = {200, "{\"busy\":false,\"step\":\"laydown\",\"index\":7,\"count\":14,\"label\":\"x\",\"state\":\"failed\",\"error\":\"35 GB are needed\",\"detail\":\"\"}"};
        CHECK(run({"watch"}) == 1 && out.str().find("stopped at step 8 of 14: x.\n  35 GB are needed") != std::string::npos);
        answers["GET /api/macos27/build"] = {200, "{\"busy\":false,\"step\":\"finish\",\"index\":13,\"count\":14,\"label\":\"Finishing\",\"state\":\"done\",\"error\":\"\",\"detail\":\"\"}"};
        CHECK(run({}) == 0 && out.str().find("macOS 27 is built") != std::string::npos);

        CHECK(run({"build"}) == 2 && calls.empty() && err.str().find("--accept-license") != std::string::npos);
        answers["POST /api/macos27/build"] = {409, "{\"ok\":false,\"error\":\"Wait until setup or the app installation has finished.\"}"};
        CHECK(run({"build", "--accept-license"}) == 4 && err.str().find("Wait until setup") != std::string::npos);
        CHECK(calls.size() == 1 && calls[0] == "POST /api/macos27/build {\"confirm\":true,\"license\":true}");
        answers["POST /api/macos27/build"] = {202, "{\"ok\":true}"};
        CHECK(run({"build", "--accept-license"}) == 0 && out.str().find("wsm macos27 watch") != std::string::npos);

        CHECK(run({"remove-26"}) == 2 && calls.empty());
        answers["POST /api/macos27/check"] = {202, "{\"ok\":true}"};
        answers["GET /api/macos27/status"] = {200, "{\"busy\":false,\"phase\":\"\",\"last\":{\"checked\":true,\"macos27\":true,\"version\":\"27.2\",\"has26\":true,\"frees_mb\":61081,\"removed\":false,\"recovery_kept\":false,\"recovery_file\":true,\"error\":\"\"}}"};
        CHECK(run({"check"}) == 0 && out.str().find("macOS 27.2 is running. macOS 26 is still on the disk (removing it frees about 61 GB).") != std::string::npos);
        CHECK(run({"build", "extra"}) == 2);
        CHECK(run({"watch", "--every", "1"}) == 2);
    }
    std::cout << "ok\n";
    return 0;
}
