// Dragging files out of Mac apps, host model (src/wsm-runtime/include/wsm/drag_model.hpp): the D offer,
// when a drag becomes a Windows drag, which files map to shared drives and which are copied, Windows
// names, and the staging command (run for real under /bin/sh on POSIX). Pure: runs anywhere.
#include "wsm/drag_model.hpp"
#include <cstdlib>
#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
using namespace wsm::runtime;
using namespace wsm::runtime::macdrag;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string D(const std::string& json) { return nt::b64_encode_str(json); }

int main() {
    const std::string root = "/Users/wsm/Windows";
    // The offer.
    {
        auto o = parse_offer(D("{\"v\":1,\"id\":\"d17-3\",\"files\":[{\"path\":\"/Users/wsm/Desktop/a b.txt\",\"bytes\":12,\"dir\":false},"
                               "{\"path\":\"relative\",\"bytes\":1},{\"path\":\"/Users/wsm/../etc/passwd\",\"bytes\":1},"
                               "{\"path\":\"/Users/wsm/Windows/C/Users/me/Pictures/\",\"bytes\":0,\"dir\":true},{\"bytes\":3},5]}"), 1000);
        CHECK(o && o->id == "d17-3" && o->at_ms == 1000 && o->files.size() == 2);
        CHECK(o && o->files[0].path == "/Users/wsm/Desktop/a b.txt" && o->files[0].bytes == 12 && !o->files[0].dir);
        CHECK(o && o->files[1].path == "/Users/wsm/Windows/C/Users/me/Pictures" && o->files[1].dir);
        CHECK(!parse_offer(D("{\"v\":1,\"id\":\"../x\",\"files\":[{\"path\":\"/a\"}]}"), 0));
        CHECK(!parse_offer(D("{\"v\":2,\"id\":\"d\",\"files\":[{\"path\":\"/a\"}]}"), 0));
        CHECK(!parse_offer(D("{\"v\":1,\"id\":\"d\",\"files\":[{\"path\":\"/a/./b\"}]}"), 0));
        CHECK(!parse_offer(D("{\"v\":1,\"id\":\"d\",\"files\":[]}"), 0));
        CHECK(!parse_offer("!!!", 0));
        CHECK(!parse_offer(D("{\"v\":1,\"id\":\"d\",\"files\":[{\"path\":\"/a\nb\"}]}"), 0));
        std::string many = "{\"v\":1,\"id\":\"d\",\"files\":[";
        for (int i = 0; i < 80; ++i) many += std::string(i ? "," : "") + "{\"path\":\"/f" + std::to_string(i) + "\",\"bytes\":1}";
        auto m = parse_offer(D(many + "]}"), 0);
        CHECK(m && m->files.size() == kMaxFiles);
        CHECK(path_ok("/a") && !path_ok("/") && !path_ok("/a/../b") && !path_ok("/a/..") && path_ok("/a/..b") && !path_ok(std::string(kMaxPath + 1, '/')));
    }
    // The gate: only an offer made during this press, once, and not stale.
    {
        Offer o; o.id = "d1"; o.files.push_back({"/a", 1, false});
        Gate g;
        CHECK(!g.on_leave(100));                        // nothing pressed, nothing offered
        g.on_press(1000);
        CHECK(!g.on_leave(1100));                       // pressed, no offer yet (it is on its way)
        o.at_ms = 1400; g.on_offer(o);
        auto got = g.on_leave(1500);
        CHECK(got && got->id == "d1");
        CHECK(!g.on_leave(1600));                       // once per press
        g.on_release();
        o.at_ms = 1700; g.on_offer(o);
        CHECK(!g.on_leave(1800));                       // released
        g.on_press(2000);                               // an offer from before this press is an old drag
        CHECK(!g.on_leave(2100));
        o.at_ms = 2050; g.on_offer(o);
        CHECK(!g.on_leave(2050 + kOfferMaxAgeMs + 1));  // stale
        g.on_press(3000);
        o.at_ms = 3001; g.on_offer(o);
        CHECK(g.pressed() && g.on_leave(3002));
    }
    // Windows names.
    {
        CHECK(windows_safe_name("/x/report.pdf") == "report.pdf");
        CHECK(windows_safe_name("/x/a:b*c?.txt") == "a_b_c_.txt");
        CHECK(windows_safe_name("/x/notes. . ") == "notes");
        CHECK(windows_safe_name("/x/CON.txt") == "_CON.txt" && windows_safe_name("/x/com1") == "_com1");
        CHECK(windows_safe_name("/x/...") == "file" && windows_safe_name("/x/ lead") == "lead");
        CHECK(windows_safe_name("/x/caf\xc3\xa9.png") == "caf\xc3\xa9.png");
        const std::string longn = windows_safe_name("/x/" + std::string(300, 'a') + ".jpeg");
        CHECK(longn.size() == 200 && longn.substr(195) == ".jpeg");
    }
    // The plan.
    {
        Offer o;
        o.id = "d9-1";
        o.files = {{"/Users/wsm/Windows/C/Users/me/a.txt", 5, false},
                   {"/Users/wsm/Windows/E/x.txt", 5, false},            // E not shared: copied
                   {"/Users/wsm/Windows/C/Users/me/Pictures", 0, true},  // a shared folder: dropped as is
                   {"/Users/wsm/Desktop/Folder", 0, true},               // a Mac folder: left out
                   {"/Users/wsm/Desktop/x.txt", 7, false},               // same name as E's: renamed
                   {"/Users/wsm/Downloads/X.TXT", 9, false},
                   {"/Users/wsm/Movies/big.mov", 2000, false}};           // over the limit below
        auto p = plan(o, root, {"C", "d"}, 100);
        CHECK(p.direct.size() == 2 && p.direct[0] == "C:\\Users\\me\\a.txt" && p.direct[1] == "C:\\Users\\me\\Pictures");
        CHECK(p.copies.size() == 3 && p.skipped == 2 && p.copy_bytes == 21);
        CHECK(p.copies[0].guest_path == "/Users/wsm/Windows/E/x.txt" && p.copies[0].name == "x.txt" && p.copies[0].staged == "Library/Caches/WSM/drag/d9-1/0");
        CHECK(p.copies[1].name == "x (2).txt" && p.copies[2].name == "X (3).TXT" && p.copies[2].staged == "Library/Caches/WSM/drag/d9-1/2");
        auto off = plan(o, root, {}, 100);                  // sharing off: every shared-drive file is copied too
        CHECK(off.direct.empty() && off.copies.size() == 4 && off.skipped == 3);
        CHECK(!plan(o, root, {"C"}).empty());
        Offer dirs; dirs.id = "d"; dirs.files = {{"/Users/wsm/Desktop/F", 0, true}};
        CHECK(plan(dirs, root, {"C"}).empty());
        Offer drive_root; drive_root.id = "d"; drive_root.files = {{"/Users/wsm/Windows/C", 0, true}};
        CHECK(plan(drive_root, root, {"C"}).direct.empty());   // a whole drive is not dropped
    }
    // Staging commands.
    {
        Plan none; none.id = "d";
        CHECK(stage_command(none).empty());
        CHECK(sh_quote("it's") == "'it'\\''s'");
        CHECK(unstage_command(none) == "rm -rf \"$HOME\"/Library/Caches/WSM/drag/d");
        Plan bad; bad.id = "../x"; bad.copies.push_back({"/a", "x", "a", 1});
        CHECK(stage_command(bad).empty() && unstage_command(bad).empty());
#ifndef _WIN32
        // For real: a fake home with awkward names, staged by /bin/sh.
        const char* tmpenv = std::getenv("TMPDIR");
        std::string home = std::string(tmpenv && *tmpenv ? tmpenv : "/tmp") + "/wsm-drag-test-" + std::to_string(getpid());
        CHECK(std::system(("rm -rf '" + home + "' && mkdir -p '" + home + "/Desk top'").c_str()) == 0);
        const std::string f1 = home + "/Desk top/it's $HOME `x`.txt", f2 = home + "/Desk top/b.txt";
        { std::ofstream(f1) << "one"; std::ofstream(f2) << "two!"; }
        Offer o; o.id = "d5-2"; o.files = {{f1, 3, false}, {f2, 4, false}};
        Plan p = plan(o, root, {});
        CHECK(p.copies.size() == 2);
        const std::string cmd = stage_command(p);
        CHECK(std::system(("HOME='" + home + "' /bin/sh -c " + sh_quote(cmd)).c_str()) == 0);
        std::ifstream s0(home + "/" + p.copies[0].staged), s1(home + "/" + p.copies[1].staged);
        std::string a, b;
        std::getline(s0, a); std::getline(s1, b);
        CHECK(a == "one" && b == "two!");
        struct stat st{};
        CHECK(stat(f1.c_str(), &st) == 0 && st.st_nlink == 2);   // a hard link, not a copy
        // A missing source fails the whole command.
        Offer gone; gone.id = "d5-3"; gone.files = {{home + "/nope", 1, false}};
        CHECK(std::system(("HOME='" + home + "' /bin/sh -c " + sh_quote(stage_command(plan(gone, root, {}))) + " 2>/dev/null").c_str()) != 0);
        CHECK(std::system(("HOME='" + home + "' /bin/sh -c " + sh_quote(unstage_command(p))).c_str()) == 0);
        CHECK(stat((home + "/" + p.copies[0].staged).c_str(), &st) != 0 && stat(f1.c_str(), &st) == 0 && st.st_nlink == 1);
        CHECK(std::system(("rm -rf '" + home + "'").c_str()) == 0);
#endif
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_drag_tests: ok\n";
    return 0;
}
