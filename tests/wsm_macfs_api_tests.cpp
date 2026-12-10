#include "wsm/macfs_api.hpp"
#include <iostream>
using namespace wsm::runtime::macfs;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static bool ok(const std::string& t) { std::string e; return validate_config(t, e); }

int main() {
    std::string err;
    // The contract's defaults and the full example are valid.
    CHECK(ok(default_config()));
    CHECK(ok("enabled=1\nmount=M:\nhome=1\ndisk=0\nread_only=0\nfolder=Projects|/Users/Shared/Projects|rw\nhide_mac_files=1\nuser=\n"));
    CHECK(ok("# comment\r\n\r\n  # indented comment\nmount=C:\\Users\\Someone\\Mac\r\nuser=jane.doe_2-x\n"));
    CHECK(ok(""));
    // Booleans are 0 or 1.
    CHECK(!ok("home=yes\n")); CHECK(!ok("enabled=\n")); CHECK(!ok("disk=2\n"));
    // Unknown keys, missing '=', spaces around keys.
    CHECK(!validate_config("letter=M:\n", err) && err.find("Unknown setting") == 0);
    CHECK(!ok("mount\n")); CHECK(!ok(" home=1\n")); CHECK(!ok("home =1\n"));
    // Mount points.
    CHECK(valid_mount("D:") && valid_mount("Z:") && valid_mount("M:"));
    CHECK(!valid_mount("C:") && !valid_mount("A:") && !valid_mount("m:") && !valid_mount("MM") && !valid_mount(""));
    CHECK(valid_mount("C:\\Mac") && valid_mount("d:\\Users\\x\\Mac Files"));
    CHECK(!valid_mount("C:\\") && !valid_mount("C:\\\\") && !valid_mount("C:/Mac") && !valid_mount("C:\\a|b") && !valid_mount("\\\\server\\share"));
    CHECK(!valid_mount("C:\\a\\\\b") && !valid_mount("C:\\a:b") && !valid_mount("relative\\path"));
    // Folders.
    CHECK(ok("folder=Code|/Users/me/Code|ro\n"));
    CHECK(ok("folder=Pipes|/Volumes/a|b|rw\n"));                       // the path may contain '|': the access is after the last one
    CHECK(!ok("folder=Code|/Users/me/Code\n"));                         // no access
    CHECK(!ok("folder=Code|Users/me|rw\n"));                            // relative Mac path
    CHECK(!ok("folder=|/x|rw\n")); CHECK(!ok("folder=a/b|/x|rw\n")); CHECK(!ok("folder=a:b|/x|rw\n")); CHECK(!ok("folder=..|/x|rw\n"));
    CHECK(!ok("folder=dot.|/x|rw\n")); CHECK(!ok("folder= lead|/x|rw\n")); CHECK(!ok("folder=a\tb|/x|rw\n"));
    CHECK(!ok("folder=Code|/x|rwx\n"));
    CHECK(!validate_config("folder=Code|/a|rw\nfolder=code|/b|ro\n", err) && err.find("Two folders") == 0);
    CHECK(!ok("folder=Home|/x|rw\n"));                                  // home=1 by default
    CHECK(ok("home=0\nfolder=Home|/x|rw\n"));
    CHECK(!ok("disk=1\nfolder=Macintosh HD|/x|rw\n"));
    CHECK(ok("folder=Macintosh HD|/x|rw\n"));
    CHECK(!ok("folder=" + std::string(64, 'n') + "|/x|rw\n"));
    CHECK(ok("folder=" + std::string(63, 'n') + "|/x|rw\n"));
    { std::string many; for (int i = 0; i < 31; ++i) many += "folder=F" + std::to_string(i) + "|/x|rw\n"; CHECK(!ok(many)); }
    { std::string many; for (int i = 0; i < 30; ++i) many += "folder=F" + std::to_string(i) + "|/x|rw\n"; CHECK(ok(many)); }
    // Users.
    CHECK(ok("user=\n")); CHECK(ok("user=jane\n")); CHECK(!ok("user=jane doe\n")); CHECK(!ok("user=a/b\n")); CHECK(!ok("user=" + std::string(65, 'a') + "\n"));
    // Size and NUL.
    CHECK(!ok(std::string(kMaxConfigBytes + 1, '#')));
    CHECK(!ok(std::string("home=1\n\0", 8)));
    CHECK(!ok("folder=x|/" + std::string(1300, 'a') + "|rw\n"));

    // parse_config: what wsmd needs.
    auto c = parse_config("");
    CHECK(c.enabled && c.mount == "M:");
    c = parse_config("enabled=0\r\nmount=Q:\n");
    CHECK(!c.enabled && c.mount == "Q:");
    c = parse_config("mount=bogus\nenabled=1\n");
    CHECK(c.enabled && c.mount == "M:");
    CHECK(open_target("M:") == "M:\\" && open_target("C:\\Mac") == "C:\\Mac");

    // rev_device_on: the wsm-fs-pci line of vm.toml.
    CHECK(rev_device_on("extra_args = [\n    \"-device\",\n    \"wsm-fs-pci,dll=C:/x/wsmfuse.dll,root=@C:/c/wsmfs.conf,attr-ms=5000,addr=0x9,rev=on\",\n]\n"));
    CHECK(rev_device_on("  \"wsm-fs-pci,rev=on,dll=x\",\r\n"));
    CHECK(!rev_device_on("  \"wsm-fs-pci,dll=x,addr=0x9\",\n"));
    CHECK(!rev_device_on("  \"wsm-fs-pci,dll=x,prev=one\",\n"));
    CHECK(!rev_device_on("# \"wsm-fs-pci,rev=on\"\n"));
    CHECK(!rev_device_on("\"virtio-net,rev=on\"\n\"wsm-fs-pci,dll=x\"\n"));

    // Status file.
    const std::string st = "{\"version\":1,\"pid\":1234,\"updated_ms\":1765400000000,\"state\":\"live\",\"mount\":\"M:\",\"mounted\":true,"
                           "\"read_only\":false,\"exports\":[\"Home\"],\"guest\":{\"status\":1,\"serving\":true,\"need_fda\":false,\"no_user\":false,"
                           "\"config_bad\":false,\"message\":\"\",\"info\":\"wsm-macfsd 1.0\"},\"stats\":{\"requests\":0,\"bytes_read\":0,"
                           "\"bytes_written\":0,\"cache_hits\":0,\"sessions\":1},\"error\":\"\"}\r\n";
    auto s = parse_status(st);
    CHECK(s.ok && s.pid == 1234 && s.updated_ms == 1765400000000LL && s.state == "live" && s.mount == "M:" && s.mounted);
    CHECK(s.raw.back() == '}' && s.raw.front() == '{');
    CHECK(status_fresh(s, 1765400004000LL) && !status_fresh(s, 1765400005001LL) && !status_fresh(s, 1765399994000LL));
    CHECK(!parse_status("").ok && !parse_status("{\"pid\":1}").ok && !parse_status("{\"pid\":1,\"updated_ms\":5").ok && !parse_status("[1]").ok);
    CHECK(!parse_status("{\"pid\":0,\"updated_ms\":5}").ok);

    // Autostart: once per VM run, 30 s after a failure, never after a Stop in this run.
    Autostart a;
    CHECK(!a.due(true, false, 0, 0));                    // no VM
    CHECK(a.due(true, false, 100, 0));
    CHECK(!a.due(false, false, 100, 0) && !a.due(true, true, 100, 0));
    a.started(false, 100, 1000);
    CHECK(!a.due(true, false, 100, 1000 + 29999) && a.due(true, false, 100, 1000 + 30000));
    a.started(true, 100, 31000);
    CHECK(!a.due(true, false, 100, 99999999));           // it stopped by itself or by hand: not again in this run
    CHECK(a.due(true, false, 200, 31001));               // the next VM run
    a.stopped_by_user(200);
    CHECK(!a.due(true, false, 200, 99999999));
    a.running_for(300);
    CHECK(!a.due(true, false, 300, 99999999));

    CHECK(exit_message(3).find("WinFsp") != std::string::npos && exit_message(77).find("77") != std::string::npos);

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "macfs_api: all tests passed\n";
    return 0;
}
