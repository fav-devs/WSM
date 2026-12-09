#include "wsm/restore_points.hpp"
#include <iostream>

using namespace wsm::runtime::rp;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static Point P(uint32_t seq, Kind k, int64_t t) { Point p; p.seq = seq; p.kind = k; p.created = t; return p; }

int main() {
    // ---- naming
    CHECK(slugify("My Test!  Mac") == "my-test-mac");
    CHECK(slugify("  --  ") == "untitled" && slugify("") == "untitled");
    CHECK(slugify("Ünï bad/../path") == "n-bad-path");
    CHECK(slugify(std::string(100, 'a'), 10) == "aaaaaaaaaa");
    CHECK(qcow2_tag(7) == "wsm-00000007" && qcow2_tag(12345678) == "wsm-12345678");
    { uint32_t s = 0; CHECK(parse_qcow2_tag("wsm-00000042", s) && s == 42);
      CHECK(!parse_qcow2_tag("wsm-42", s) && !parse_qcow2_tag("foo-00000042", s) && !parse_qcow2_tag("wsm-0000004x", s)); }
    CHECK(clean_label("  Before \"Xcode\" 16\\ ", "x") == "Before Xcode 16");
    CHECK(clean_label("   ", "Restore point") == "Restore point");
    CHECK(clean_label(std::string(200, 'z'), "x").size() == 60);
    CHECK(parse_kind("auto") == Kind::Auto && parse_kind("anything") == Kind::Manual);

    // ---- retention: oldest auto points beyond N; manual untouched
    {
        std::vector<Point> v = {P(1, Kind::Auto, 100), P(2, Kind::Manual, 50), P(3, Kind::Auto, 300), P(4, Kind::Auto, 200), P(5, Kind::Manual, 10)};
        auto r = select_for_retention(v, 2);
        CHECK(r.size() == 1 && r[0] == 1);
        r = select_for_retention(v, 1);
        CHECK(r.size() == 2 && r[0] == 1 && r[1] == 4);
        r = select_for_retention(v, 0);
        CHECK(r.size() == 3 && r[0] == 1 && r[1] == 4 && r[2] == 3);
        CHECK(select_for_retention(v, 3).empty() && select_for_retention(v, 10).empty());
        CHECK(select_for_retention(v, -1).empty());                     // keep everything
        CHECK(select_for_retention({}, 2).empty());
        std::vector<Point> manual = {P(1, Kind::Manual, 1), P(2, Kind::Manual, 2)};
        CHECK(select_for_retention(manual, 0).empty());                 // never a manual point
        std::vector<Point> same = {P(9, Kind::Auto, 5), P(8, Kind::Auto, 5)};
        auto t = select_for_retention(same, 1);
        CHECK(t.size() == 1 && t[0] == 8);                              // ties: lower sequence is older
    }

    // ---- space math
    {
        std::string why;
        CHECK(can_create(20 * kGiB, 6 * kMiB, kDefaultReserve));
        CHECK(!can_create(8 * kGiB, 6 * kMiB, kDefaultReserve, &why) && !why.empty());
        CHECK(can_create(8 * kGiB + 8 * kMiB, 6 * kMiB, kDefaultReserve));
        CHECK(!can_create(0, 0, 0 + kDefaultReserve));
        CHECK(can_create(3 * kMiB, 0, 0));                              // reserve 0 is allowed, cost still counts
        CHECK(!can_create(1 * kMiB, 0, 0));
        CHECK(grown_since(60 * kGiB, 48 * kGiB) == 12 * kGiB);
        CHECK(grown_since(40 * kGiB, 48 * kGiB) == 0);                  // image can shrink after a compact
        CHECK(can_restore(300 * kMiB) && !can_restore(100 * kMiB, &why));
        CHECK(!can_clone(48 * kGiB, 25 * kGiB, kDefaultReserve, &why) && !why.empty());
        CHECK(can_clone(10 * kGiB, 25 * kGiB, kDefaultReserve));
        CHECK(can_clone(17 * kGiB, 25 * kGiB, kDefaultReserve) && !can_clone(17 * kGiB + 1, 25 * kGiB, kDefaultReserve));
    }

    // ---- qemu-img output
    {
        const std::string out =
            "Snapshot list:\n"
            "ID      TAG               VM_SIZE                DATE        VM_CLOCK     ICOUNT\n"
            "1       wsm-00000001          0 B 2026-12-08 23:20:40  0000:00:00.000          0\n"
            "2       wsm-00000003      0 B   2026-12-09 01:00:00  0000:00:00.000          0\n"
            "3       other tag    12.5 MiB 2026-12-09 01:00:00 0000:00:00.000 0\n";
        auto v = parse_snapshot_list(out);
        CHECK(v.size() == 3 && v[0].tag == "wsm-00000001" && v[1].tag == "wsm-00000003" && v[0].id == "1");
        CHECK(v[1].unix_time - v[0].unix_time == 1 * 3600 + 39 * 60 + 20);
        CHECK(v[0].unix_time == 1796772040);                            // 2026-12-08 23:20:40 as UTC
        CHECK(parse_snapshot_list("").empty() && parse_snapshot_list("Snapshot list:\nID TAG\n").empty());
        CHECK(parse_progress("    (12.34/100%)\r    (45.60/100%)") == 45.6 && parse_progress("nothing") == -1);
        const std::string info = "{\n \"children\": [ {\"virtual-size\": 459264, \"actual-size\": 459264} ],\n \"virtual-size\": 1073741824,\n \"actual-size\": 459264\n}";
        CHECK(json_uint_last(info, "virtual-size") == 1073741824 && json_uint_last(info, "missing") == 0);
    }

    // ---- journal: round trip and recovery planning
    {
        Journal j; j.op = "restore"; j.seq = 17; j.a = "C:\\x\\wsm \"q\"\\y"; j.step = "started";
        Journal k;
        CHECK(journal_from_json(journal_to_json(j), k));
        CHECK(k.op == "restore" && k.seq == 17 && k.a == j.a && k.step == "started" && k.b.empty());
        CHECK(!journal_from_json("", k) && !journal_from_json("{\"x\":1}", k) && !journal_from_json("{\"op\":\"\"}", k));
        CHECK(plan_recovery(j) == Recovery::RedoRestore);
        j.op = "create"; CHECK(plan_recovery(j) == Recovery::RedoCreate);
        j.op = "delete"; CHECK(plan_recovery(j) == Recovery::RedoDelete);
        j.op = "activate"; CHECK(plan_recovery(j) == Recovery::RedoActivate);
        j.op = "clone"; CHECK(plan_recovery(j) == Recovery::DropPartialClone);
        j.op = "weird"; CHECK(plan_recovery(j) == Recovery::Unknown);
        //                          default chosen parked
        CHECK(activate_resume_step(true, true, false) == 1);             // nothing renamed yet
        CHECK(activate_resume_step(false, true, true) == 2);             // crashed between the two renames
        CHECK(activate_resume_step(true, false, true) == 0);             // finished
        CHECK(activate_resume_step(false, false, true) == -1);           // inconsistent: touch nothing
        CHECK(activate_resume_step(true, true, true) == -1);
    }

    // ---- clone: vm.toml rewrite, mac, names
    {
        const std::string old_dir = "C:/Users/me/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-default";
        const std::string new_dir = "C:/Users/me/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-clone-test";
        const std::string toml =
            "name = \"wsm-default\"\nprofile = \"q35-x86_64\"\ncpus = 5\nextra_args = [\n    \"-qmp\",\n"
            "    \"unix:" + old_dir + "/wsm-in.sock,server=on,wait=off\",\n]\n[display]\nresolution = \"1920x1080\"\n"
            "[network]\nenabled = true\nmac = \"52:54:00:30:70:2c\"\nssh_port = 2222\n[logs]\nlevel = \"info\"\n[q35]\nname = \"keep\"\n";
        const std::string r = retarget_vm_toml(toml, old_dir, new_dir, "wsm-clone-test", mac_from_bytes(0xAB, 0x01, 0xff), 2290);
        CHECK(r.find("name = \"wsm-clone-test\"\n") == 0);
        CHECK(r.find(new_dir + "/wsm-in.sock") != std::string::npos && r.find(old_dir) == std::string::npos);
        CHECK(r.find("mac = \"52:54:00:ab:01:ff\"") != std::string::npos && r.find("52:54:00:30:70:2c") == std::string::npos);
        CHECK(r.find("ssh_port = 2290") != std::string::npos && r.find("2222") == std::string::npos);
        CHECK(r.find("[q35]\nname = \"keep\"") != std::string::npos);    // only the top-level name changes
        CHECK(r.find("cpus = 5") != std::string::npos && r.find("resolution = \"1920x1080\"") != std::string::npos);
        const std::string crlf = retarget_vm_toml("name = \"a\"\r\n[network]\r\nmac = \"x\"\r\nssh_port = 1\r\n", "", "", "n", "52:54:00:00:00:01", 5);
        CHECK(crlf == "name = \"n\"\r\n[network]\r\nmac = \"52:54:00:00:00:01\"\r\nssh_port = 5\r\n");
        const std::string kept = retarget_vm_toml(toml, old_dir, new_dir, "wsm-default", "", 0);
        CHECK(kept.find("mac = \"52:54:00:30:70:2c\"") != std::string::npos && kept.find("ssh_port = 2222") != std::string::npos);
        CHECK(mac_from_bytes(0, 0, 0) == "52:54:00:00:00:00");

        CHECK(clone_dir_name("My Test", {}) == "wsm-clone-my-test");
        CHECK(clone_dir_name("My Test", {"wsm-default", "wsm-clone-my-test"}) == "wsm-clone-my-test-2");
        CHECK(clone_dir_name("My Test", {"wsm-clone-my-test", "wsm-clone-my-test-2"}) == "wsm-clone-my-test-3");
        CHECK(valid_vm_dir_name("wsm-default") && valid_vm_dir_name("wsm-clone-a-1"));
        CHECK(!valid_vm_dir_name("..") && !valid_vm_dir_name("wsm-clone-..\\x") && !valid_vm_dir_name("other") && !valid_vm_dir_name("wsm-clone-a/b") && !valid_vm_dir_name(""));
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_restore_points_tests: all passed\n";
    return 0;
}
