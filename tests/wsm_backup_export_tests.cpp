#include "wsm/backup_export.hpp"
#include <iostream>
using namespace wsm::runtime::bk;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    CHECK(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    { Sha256 h; std::string a(1000, 'a'); for (int i = 0; i < 1000; ++i) h.update(a.data(), a.size()); CHECK(h.hex() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"); }
    { Sha256 h; h.update("a", 1); h.update("bc", 2); CHECK(h.hex() == sha256_hex("abc")); CHECK(h.hex() == sha256_hex("abc")); }   // hex() does not consume the state

    Manifest m; m.seq = 7; m.name = "Xcode \"installed\""; m.notes = "line\nbreak"; m.kind = "manual"; m.wsm_version = "0.2.7"; m.created = 1700000000; m.exported = 1700000100; m.disk_virtual_bytes = 64 * kGiB;
    m.files = {{"disk.qcow2", 123456, sha256_hex("d")}, {"OVMF_VARS.fd", 540672, sha256_hex("v")}};
    Manifest r; std::string err;
    CHECK(manifest_from_json(manifest_to_json(m), r, err) && r == m);
    auto bad = [&](const std::string& j) { Manifest x; std::string e; return !manifest_from_json(j, x, e); };
    CHECK(bad("{}")); CHECK(bad("nope")); CHECK(bad("{\"format\":2,\"files\":[]}"));
    std::string base = manifest_to_json(m);
    { Manifest x = m; x.files[1].name = "..\\evil.exe"; CHECK(bad(manifest_to_json(x))); }
    { Manifest x = m; x.files[1].name = "C:\\x"; CHECK(bad(manifest_to_json(x))); }
    { Manifest x = m; x.files[1].name = "disk.qcow2"; CHECK(bad(manifest_to_json(x))); }
    { Manifest x = m; x.files[0].sha256 = "xyz"; CHECK(bad(manifest_to_json(x))); }
    { Manifest x = m; x.files.erase(x.files.begin()); CHECK(bad(manifest_to_json(x))); }
    CHECK(manifest_from_json(manifest_to_json(m), r, err));

    CHECK(export_folder_name(7, "xcode") == "wsm-backup-0007-xcode");
    CHECK(valid_destination("E:\\WSM backups")); CHECK(valid_destination("\\\\nas\\backups\\wsm")); CHECK(valid_destination("E:/x"));
    CHECK(!valid_destination("backups")); CHECK(!valid_destination("E:\\a\\..\\b")); CHECK(!valid_destination("..\\x")); CHECK(!valid_destination("E:\\a|b"));
    CHECK(!valid_destination("\\\\\\x")); CHECK(!valid_destination(""));
    CHECK(inside("C:\\Users\\a\\WSM\\runtime\\reims-ctl\\vms\\wsm-default\\x", "c:/users/a/wsm/runtime/reims-ctl/vms"));
    CHECK(inside("C:\\Users\\a\\WSM\\runtime\\reims-ctl\\vms", "C:\\Users\\a\\WSM\\runtime\\reims-ctl\\vms\\"));
    CHECK(!inside("C:\\Users\\a\\WSM\\runtime\\reims-ctl\\vms2", "C:\\Users\\a\\WSM\\runtime\\reims-ctl\\vms"));

    CHECK(can_export(100 * kGiB, export_estimate(40 * kGiB, 7 * kMiB))); CHECK(!can_export(40 * kGiB, export_estimate(40 * kGiB, 7 * kMiB)));
    std::string why; CHECK(!can_export(1 * kGiB, 5 * kGiB, &why) && why.find("GB") != std::string::npos);
    CHECK(can_import(20 * kGiB, 30 * kGiB, 8 * kGiB)); CHECK(!can_import(20 * kGiB, 27 * kGiB, 8 * kGiB, &why));

    State s; s.seq = 3; s.next = Stage::Sidecars; s.disk = {"disk.qcow2", 99, sha256_hex("x")}; s.sidecars = {{"OVMF_VARS.fd", 5, sha256_hex("y")}};
    State t; CHECK(state_from_json(state_to_json(s), t) && t == s);
    CHECK(state_from_json("{\"seq\":3,\"next\":\"manifest\",\"disk\":{\"bytes\":1,\"sha256\":\"bad\"}}", t) && t.next == Stage::Disk);   // untrusted claim restarts
    CHECK(!state_from_json("[", t));
    CHECK(resume_stage(s, 3, true) == Stage::Sidecars); CHECK(resume_stage(s, 4, true) == Stage::Disk); CHECK(resume_stage(s, 3, false) == Stage::Disk);
    CHECK(resume_stage(State{}, 0, true) == Stage::Disk);

    FileEntry e{"disk.qcow2", 10, sha256_hex("q")};
    CHECK(check_file(true, 10, sha256_hex("q"), e) == Check::Ok); CHECK(check_file(false, 0, "", e) == Check::Missing);
    CHECK(check_file(true, 11, sha256_hex("q"), e) == Check::WrongSize); CHECK(check_file(true, 10, sha256_hex("z"), e) == Check::WrongHash);
    CHECK(resume_offset(0, 100) == 0); CHECK(resume_offset(40, 100) == 40); CHECK(resume_offset(100, 100) == 0); CHECK(resume_offset(120, 100) == 0);

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "backup export logic (sha-256, manifest, destination checks, space, resume state) verified.\n";
}
