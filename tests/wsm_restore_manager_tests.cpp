// Integration test of SnapshotManager against a scratch root with tiny qcow2 disks (never the real VM).
// Needs qemu-img: $WSM_TEST_QEMU_IMG or the installed WSM's; skips (exit 0) when there is none.
#include "wsm/restore_manager.hpp"

#include <windows.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;
using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
#define CHECK_ERR(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c " (" << err << ")\n"; ++failures; } } while (0)

static std::string g_qi, g_root, g_vm;

static int sh(const std::string& cmd) { return std::system(("\"" + cmd + "\" >nul 2>&1").c_str()); }
static void put(const std::string& p, const std::string& t) { fs::create_directories(fs::path(p).parent_path()); std::ofstream(p, std::ios::binary | std::ios::trunc) << t; }
static std::string get(const std::string& p) { std::ifstream f(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(f)), {}); }
// Writes `n` bytes of `byte` at the start of the guest-visible disk.
static void write_pattern(const std::string& qcow, char byte, size_t n = 1 << 20) {
    const std::string raw = g_root + "\\pattern.raw";
    put(raw, std::string(n, byte));
    sh("\"" + g_qi + "\" convert -n -f raw -O qcow2 \"" + raw + "\" \"" + qcow + "\"");
}
static char first_byte(const std::string& qcow) {
    const std::string raw = g_root + "\\readback.raw";
    sh("\"" + g_qi + "\" convert -f qcow2 -O raw \"" + qcow + "\" \"" + raw + "\"");
    std::ifstream f(raw, std::ios::binary);
    char c = 0; f.read(&c, 1);
    return c;
}
static int count_tag(const std::string& qcow, const std::string& tag) {
    const std::string out = g_root + "\\snap.txt";
    std::system(("\"\"" + g_qi + "\" snapshot -l -U \"" + qcow + "\" > \"" + out + "\" 2>&1\"").c_str());
    const std::string t = get(out);
    int n = 0; size_t p = 0;
    while ((p = t.find(tag, p)) != std::string::npos) { ++n; p += tag.size(); }
    return n;
}
static std::string disk(const std::string& dir = "wsm-default") { return g_root + "\\runtime\\reims-ctl\\vms\\" + dir + "\\disk.qcow2"; }
static std::string vmp(const std::string& dir = "wsm-default") { return g_root + "\\runtime\\reims-ctl\\vms\\" + dir; }

static void make_vm() {
    std::error_code ec;
    fs::remove_all(g_root, ec);
    fs::create_directories(vmp());
    sh("\"" + g_qi + "\" create -f qcow2 \"" + disk() + "\" 64M");
    std::string d = vmp(); for (auto& c : d) if (c == '\\') c = '/';
    put(vmp() + "\\vm.toml",
        "name = \"wsm-default\"\ncpus = 2\nextra_args = [\n    \"-qmp\",\n    \"unix:" + d + "/wsm-in.sock,server=on,wait=off\",\n]\n"
        "[network]\nenabled = true\nmac = \"52:54:00:30:70:2c\"\nssh_port = 2222\n[logs]\nenabled = false\n");
    put(vmp() + "\\OVMF_VARS.fd", "VARS-A");
    put(vmp() + "\\OVMF_CODE.fd", "CODE");
    put(vmp() + "\\opencore.qcow2", "OC-A");
}

int main() {
    const char* e = std::getenv("WSM_TEST_QEMU_IMG");
    g_qi = e ? e : "";
    if (g_qi.empty()) {
        const char* la = std::getenv("LOCALAPPDATA");
        if (la) g_qi = std::string(la) + "\\Programs\\WSM\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    }
    if (!fs::exists(g_qi)) { std::cout << "wsm_restore_manager_tests: qemu-img not found, skipped\n"; return 0; }
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp);
    g_root = std::string(tmp) + "wsm-restore-test-" + std::to_string(GetCurrentProcessId());
    make_vm();

    bool busy = false;
    SnapshotManager m(g_root, g_qi);
    m.set_busy_probe([&] { return busy; });
    std::string err;
    std::vector<SnapshotManager::PointView> pts;

    // ---- create
    write_pattern(disk(), 'A');
    uint32_t s1 = 0, s2 = 0;
    CHECK_ERR(m.create("First", "my notes \"quoted\"", rp::Kind::Manual, "", err, &s1));
    CHECK(s1 == 1 && !m.journal_pending());
    CHECK(count_tag(disk(), "wsm-00000001") == 1);
    CHECK(fs::exists(vmp() + "\\restore-points\\wsm-00000001\\OVMF_VARS.fd") && get(vmp() + "\\restore-points\\wsm-00000001\\opencore.qcow2") == "OC-A");
    CHECK(m.list(pts, err) && pts.size() == 1 && pts[0].p.name == "First" && pts[0].p.notes == "my notes quoted" && pts[0].p.kind == rp::Kind::Manual);
    CHECK(m.image_has_points());

    // ---- a snapshot WSM didn't make is never listed or touched
    sh("\"" + g_qi + "\" snapshot -c user-snap \"" + disk() + "\"");
    CHECK(m.list(pts, err) && pts.size() == 1);

    // ---- restore brings back disk + firmware files, and keeps a safety point
    write_pattern(disk(), 'B');
    put(vmp() + "\\OVMF_VARS.fd", "VARS-B");
    CHECK_ERR(m.create("Second", "", rp::Kind::Manual, "", err, &s2));
    write_pattern(disk(), 'C');
    CHECK(first_byte(disk()) == 'C');
    CHECK_ERR(m.restore(s1, false, err));
    CHECK(first_byte(disk()) == 'A');
    CHECK(get(vmp() + "\\OVMF_VARS.fd") == "VARS-A");
    CHECK(m.list(pts, err) && pts.size() == 3);                 // First, Second, "Before restore"
    uint32_t safety = 0;
    for (auto& p : pts) if (p.p.reason == "restore") { safety = p.p.seq; CHECK(p.p.kind == rp::Kind::Auto && p.p.name == "Before restore"); }
    CHECK(safety != 0);
    CHECK_ERR(m.restore(safety, true, err));                    // undo the restore: the state with C comes back
    CHECK(first_byte(disk()) == 'C');
    CHECK(count_tag(disk(), "user-snap") == 1);                 // still there

    // ---- refuses while the Mac runs
    busy = true;
    CHECK(!m.create("x", "", rp::Kind::Manual, "", err) && err.find("Shut the Mac down") != std::string::npos);
    CHECK(!m.restore(s1, false, err) && !m.remove(s1, err) && !m.clone("c", 0, false, err) && !m.activate("wsm-clone-c", err));
    CHECK(first_byte(disk()) == 'C' && m.auto_point("update", "x") == "skipped_running");
    busy = false;

    // ---- space gate (an absurd reserve)
    { SnapshotManager::Settings st = m.settings(); st.reserve_gb = 500; CHECK_ERR(m.set_settings(st, err));
      CHECK(!m.create("big", "", rp::Kind::Manual, "", err) && err.find("free") != std::string::npos);
      auto sp = m.space(); CHECK(!sp.can_create && sp.free_bytes > 0 && sp.disk_virtual_bytes == 64 * rp::kMiB);
      st.reserve_gb = 1; CHECK_ERR(m.set_settings(st, err)); CHECK(m.space().can_create); }

    // ---- retention: only the newest auto points stay, manual ones never go
    { SnapshotManager::Settings st = m.settings(); st.max_auto = 2; CHECK_ERR(m.set_settings(st, err)); }
    for (int i = 0; i < 4; ++i) { Sleep(1100); CHECK_ERR(m.create("auto " + std::to_string(i), "", rp::Kind::Auto, "risky", err)); }
    CHECK(m.list(pts, err));
    { int autos = 0, manual = 0; for (auto& p : pts) (p.p.kind == rp::Kind::Auto ? autos : manual)++; CHECK(autos == 2 && manual == 2); }

    // ---- rename, delete
    CHECK_ERR(m.rename(s1, "Renamed", "n", err));
    CHECK(m.list(pts, err));
    { bool f = false; for (auto& p : pts) if (p.p.seq == s1) f = p.p.name == "Renamed" && p.p.notes == "n"; CHECK(f); }
    CHECK_ERR(m.remove(s2, err));
    CHECK(count_tag(disk(), "wsm-00000002") == 0 && !fs::exists(vmp() + "\\restore-points\\wsm-00000002"));
    CHECK_ERR(m.remove(s2, err));                                // deleting twice is harmless
    CHECK(first_byte(disk()) == 'C');

    // ---- clone: new mac / port / paths, from now and from a point; the source is untouched
    std::string dest;
    CHECK_ERR(m.clone("My Test!", 0, false, err, &dest));
    CHECK(dest == "wsm-clone-my-test" && fs::exists(disk(dest)) && first_byte(disk(dest)) == 'C');
    { std::string t = get(vmp(dest) + "\\vm.toml");
      CHECK(t.find("name = \"wsm-clone-my-test\"") == 0 && t.find("wsm-clone-my-test/wsm-in.sock") != std::string::npos);
      CHECK(t.find("52:54:00:30:70:2c") == std::string::npos && t.find("ssh_port = 2222") == std::string::npos && t.find("ssh_port = ") != std::string::npos);
      CHECK(get(vmp(dest) + "\\OVMF_CODE.fd") == "CODE"); }
    CHECK(count_tag(disk(dest), "wsm-0") == 0);                  // a clone starts with a clean history
    std::string dest2;
    CHECK_ERR(m.clone("My Test", s1, true, err, &dest2));
    CHECK(dest2 == "wsm-clone-my-test-2" && first_byte(disk(dest2)) == 'A' && get(vmp(dest2) + "\\OVMF_VARS.fd") == "VARS-A");
    CHECK(first_byte(disk()) == 'C' && !fs::exists(vmp(dest) + ".partial"));
    CHECK(m.vms().size() == 3);

    // ---- active VM switch: directories swap, the clone becomes wsm-default, the old Mac is parked by label
    CHECK_ERR(m.activate(dest2, err));
    CHECK(first_byte(disk()) == 'A' && !fs::exists(vmp(dest2)) && !m.journal_pending());
    { std::string t = get(vmp() + "\\vm.toml"); CHECK(t.find("name = \"wsm-default\"") == 0 && t.find("/wsm-default/wsm-in.sock") != std::string::npos); }
    { bool parked = false; for (auto& v : m.vms()) if (v.label == "Original Mac" && !v.active && first_byte(disk(v.dir)) == 'C') parked = true; CHECK(parked); }
    CHECK(!m.activate("wsm-default", err) && !m.activate("..\\x", err));
    { std::string back; for (auto& v : m.vms()) if (v.label == "Original Mac") back = v.dir; CHECK(!back.empty());
      CHECK_ERR(m.activate(back, err)); CHECK(first_byte(disk()) == 'C' && m.vms().front().label == "Original Mac" && m.vms().front().active); }

    // ---- crash recovery (journal left behind): redo restore, redo create, drop partial clone, finish a half swap
    write_pattern(disk(), 'D');
    put(g_root + "\\runtime\\config\\restore-journal.json", rp::journal_to_json([&] { rp::Journal j; j.op = "restore"; j.seq = s1; j.step = "started"; return j; }()) + "\n");
    { std::string note; m.recover(note); CHECK(!note.empty() && !m.journal_pending() && first_byte(disk()) == 'A'); }
    sh("\"" + g_qi + "\" snapshot -c wsm-00000099 \"" + disk() + "\"");              // crashed after qemu-img, before sidecars/index
    put(g_root + "\\runtime\\config\\restore-journal.json", rp::journal_to_json([&] { rp::Journal j; j.op = "create"; j.seq = 99; j.a = "Recovered"; j.c = "manual|"; return j; }()) + "\n");
    { std::string note; m.recover(note); CHECK(!m.journal_pending() && count_tag(disk(), "wsm-00000099") == 1 && fs::exists(vmp() + "\\restore-points\\wsm-00000099\\OVMF_VARS.fd"));
      CHECK(m.list(pts, err)); bool f = false; for (auto& p : pts) if (p.p.seq == 99) f = p.p.name == "Recovered"; CHECK(f); }
    fs::create_directories(vmp("wsm-clone-half") + ".partial");
    put(g_root + "\\runtime\\config\\restore-journal.json", rp::journal_to_json([&] { rp::Journal j; j.op = "clone"; j.a = "wsm-default"; j.b = "wsm-clone-half"; return j; }()) + "\n");
    { std::string note; m.recover(note); CHECK(!m.journal_pending() && !fs::exists(vmp("wsm-clone-half") + ".partial")); }
    { // half-done swap: wsm-default already moved to the parked name, the chosen clone not yet renamed
      std::string chosen; for (auto& v : m.vms()) if (!v.active) { chosen = v.dir; break; }
      CHECK(!chosen.empty());
      write_pattern(disk(chosen), 'E');
      const std::string parked = "wsm-clone-parked-x";
      fs::rename(vmp(), vmp(parked));
      put(g_root + "\\runtime\\config\\restore-journal.json", rp::journal_to_json([&] { rp::Journal j; j.op = "activate"; j.a = "wsm-default"; j.b = chosen; j.c = parked; return j; }()) + "\n");
      std::string note; m.recover(note);
      CHECK(!m.journal_pending() && fs::exists(disk()) && first_byte(disk()) == 'E' && first_byte(disk(parked)) == 'A'); }

    // ---- while a journal is pending nothing else may start
    put(g_root + "\\runtime\\config\\restore-journal.json", "{\"op\":\"restore\",\"seq\":1}\n");
    CHECK(m.journal_pending() && !m.create("y", "", rp::Kind::Manual, "", err));
    std::error_code ec; fs::remove(g_root + "\\runtime\\config\\restore-journal.json", ec);

    fs::remove_all(g_root, ec);
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_restore_manager_tests: all passed\n";
    return 0;
}
