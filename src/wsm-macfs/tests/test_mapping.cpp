// Windows-facing mapping (errno -> NTSTATUS, times, attributes, open flags, patterns, symlink targets) and the
// macfs.conf parser. Portable parts of the WinFsp service, tested on Linux.
#include "test_util.hpp"
#include "wsm/macfs/fs_mapping.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/name_codec.hpp"
#include "wsm/macfs/service_config.hpp"

#include "wsm_fs_proto.h"
#include "macfs_server.h"

using namespace wsm::macfs;

namespace {
std::u16string U(const char* s) { std::u16string o; utf8_to_utf16(s, o); return o; }
Attr file(uint32_t mode = 0100644) { Attr a; a.mode = mode; a.size = 10; return a; }
}  // namespace

TEST(errno_mapping) {
    CHECK_EQ(errno_to_ntstatus(0), nt::S_SUCCESS);
    CHECK_EQ(errno_to_ntstatus(-lx::NOENT), nt::S_OBJECT_NAME_NOT_FOUND);
    CHECK_EQ(errno_to_ntstatus(-lx::NOENT, true), nt::S_OBJECT_PATH_NOT_FOUND);
    CHECK_EQ(errno_to_ntstatus(-lx::NOTDIR, true), nt::S_OBJECT_PATH_NOT_FOUND);
    CHECK_EQ(errno_to_ntstatus(-lx::ACCES), nt::S_ACCESS_DENIED);
    CHECK_EQ(errno_to_ntstatus(-lx::PERM), nt::S_ACCESS_DENIED);
    CHECK_EQ(errno_to_ntstatus(-lx::EXIST), nt::S_OBJECT_NAME_COLLISION);
    CHECK_EQ(errno_to_ntstatus(-lx::NOTEMPTY), nt::S_DIRECTORY_NOT_EMPTY);
    CHECK_EQ(errno_to_ntstatus(-lx::ROFS), nt::S_MEDIA_WRITE_PROTECTED);
    CHECK_EQ(errno_to_ntstatus(-lx::NOSPC), nt::S_DISK_FULL);
    CHECK_EQ(errno_to_ntstatus(-lx::NOTCONN), nt::S_DEVICE_NOT_CONNECTED);
    CHECK_EQ(errno_to_ntstatus(-lx::TIMEDOUT), nt::S_IO_TIMEOUT);
    CHECK_EQ(errno_to_ntstatus(-lx::ISDIR), nt::S_FILE_IS_A_DIRECTORY);
    CHECK_EQ(errno_to_ntstatus(-lx::XDEV), nt::S_NOT_SAME_DEVICE);
    CHECK_EQ(errno_to_ntstatus(-9999), nt::S_IO_DEVICE_ERROR);
    // every mapped error is an error (high bits 11)
    for (int e = 1; e < 140; ++e) CHECK((errno_to_ntstatus(-e) & 0xC0000000u) == 0xC0000000u);
}

TEST(time_mapping) {
    CHECK_EQ(unix_ns_to_filetime(0), 116444736000000000ULL);
    CHECK_EQ(filetime_to_unix_ns(116444736000000000ULL), 0);
    const int64_t t = 1765400000123456700LL;   // 100 ns aligned
    CHECK_EQ(filetime_to_unix_ns(unix_ns_to_filetime(t)), t);
    CHECK_EQ(filetime_to_unix_ns(unix_ns_to_filetime(-1000)), -1000);   // before 1970
    CHECK_EQ(unix_ns_to_filetime(-150), 116444736000000000ULL - 2);      // floor
    CHECK(unix_ns_to_filetime(INT64_MIN) >= 1);                         // never 0 ("not set")
    CHECK(filetime_to_unix_ns(UINT64_MAX) > 0);
}

TEST(attributes) {
    AttrPolicy p;
    CHECK_EQ(windows_attributes(file(), "a.txt", p), fa::A_ARCHIVE);
    CHECK_EQ(windows_attributes(file(0100444), "a.txt", p), fa::A_ARCHIVE | fa::A_READONLY);
    Attr d; d.mode = 0040755;
    CHECK_EQ(windows_attributes(d, "Docs", p), fa::A_DIRECTORY);
    d.mode = 0040555;
    CHECK_EQ(windows_attributes(d, "Docs", p), fa::A_DIRECTORY);   // never read-only on folders
    CHECK_EQ(windows_attributes(file(), ".bashrc", p), fa::A_ARCHIVE | fa::A_HIDDEN);
    AttrPolicy show; show.hide_dotfiles = false;
    CHECK_EQ(windows_attributes(file(), ".bashrc", show), fa::A_ARCHIVE);
    Attr h = file(); h.bsd_flags = 0x8000;
    CHECK_EQ(windows_attributes(h, "x", show), fa::A_ARCHIVE | fa::A_HIDDEN);
    Attr nw = file(); nw.af = WSMFS_REV_AF_NOWRITE;
    CHECK_EQ(windows_attributes(nw, "x", p), fa::A_ARCHIVE | fa::A_READONLY);
    AttrPolicy ro; ro.read_only = true;
    CHECK_EQ(windows_attributes(file(), "x", ro), fa::A_ARCHIVE | fa::A_READONLY);
    Attr l; l.mode = 0120777;
    CHECK_EQ(windows_attributes(l, "ln", p), fa::A_REPARSE_POINT);
    CHECK_EQ(windows_attributes(l, "ln", p, true), fa::A_REPARSE_POINT | fa::A_DIRECTORY);
    CHECK_EQ(mode_for_readonly(0100644, true), 0100444u);
    CHECK_EQ(mode_for_readonly(0100444, false), 0100644u);
    CHECK_EQ(mode_for_readonly(0100464, false), 0100664u);
    Attr s = file(); s.size = 1;
    CHECK_EQ(allocation_size(s), 4096u);
    s.size = 4096;
    CHECK_EQ(allocation_size(s), 4096u);
    s.size = 0;
    CHECK_EQ(allocation_size(s), 0u);
}

TEST(open_flags) {
    CHECK_EQ(lx_open_flags(0x1, false), 0u);            // read
    CHECK_EQ(lx_open_flags(0x2, false), 1u);            // write
    CHECK_EQ(lx_open_flags(0x3, false), 2u);            // read+write
    CHECK_EQ(lx_open_flags(0x4 | 0x1, false), 2u);      // append+read
    CHECK_EQ(lx_open_flags(0x100, false), 0u);          // attributes only
    CHECK_EQ(lx_open_flags(0x10000, false), 0u);        // delete only
    CHECK_EQ(lx_open_flags(0x3, true), 0u);             // directories: always read
}

TEST(patterns) {
    CHECK(name_matches(u"*", u"anything"));
    CHECK(name_matches(u"*.*", u"noext"));
    CHECK(name_matches(u"*.txt", u"a.TXT"));
    CHECK(!name_matches(u"*.txt", u"a.txt.bak"));
    CHECK(name_matches(u"a?c", u"abc"));
    CHECK(!name_matches(u"a?c", u"ac"));
    CHECK(name_matches(u"ABC", u"abc"));
    CHECK(name_matches(U("\xC3\x89T\xC3\x89"), U("\xC3\xA9t\xC3\xA9")));   // ÉTÉ vs été
    CHECK(name_matches(u"<.txt", u"x.txt"));
    CHECK(name_matches(u"a\"", u"a"));
    CHECK(name_matches(u"a\"", u"a."));
    CHECK(!name_matches(u"abc", u"abcd"));
    CHECK(name_matches(u"**********************************************************************x", u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaax"));
}

TEST(symlink_targets) {
    const ExportRoot roots[] = {{"Home", "/Users/me"}, {"Macintosh HD", "/"}, {"Proj", "/Users/Shared/Proj"}};
    std::u16string w;
    bool abs = false;
    CHECK(link_target_to_windows("Home/a/ln", "../b/c.txt", roots, 3, w, abs));
    CHECK(w == u"..\\b\\c.txt" && !abs);
    CHECK(link_target_to_windows("Home/a/ln", "x:y", roots, 3, w, abs));
    CHECK(w == U("x\xEF\xBC\x85" "3Ay"));
    CHECK(!link_target_to_windows("Home/ln", "../../etc", roots, 3, w, abs));   // above the volume root
    CHECK(!link_target_to_windows("Home/ln", "../Proj/x", roots, 3, w, abs));   // into another export: Mac path differs
    CHECK(link_target_to_windows("Home/ln", "/Users/Shared/Proj/x", roots, 3, w, abs));
    CHECK(w == u"\\Proj\\x" && abs);   // the longest export prefix wins
    CHECK(link_target_to_windows("Home/ln", "/etc/hosts", roots, 3, w, abs));
    CHECK(w == u"\\Macintosh HD\\etc\\hosts");
    CHECK(!link_target_to_windows("Home/ln", "/etc/hosts", roots, 1, w, abs));   // no export holds it
    CHECK(!link_target_to_windows("Home/ln", "", roots, 3, w, abs));

    std::string m;
    CHECK(windows_target_to_mac("Home/a/ln", u"..\\b\\c.txt", roots, 3, m));
    CHECK(m == "../b/c.txt");
    CHECK(windows_target_to_mac("Home/a/ln", u"\\Proj\\x", roots, 3, m));
    CHECK(m == "/Users/Shared/Proj/x");
    CHECK(windows_target_to_mac("Home/a/ln", u"\\??\\M:\\Home\\x", roots, 3, m));
    CHECK(m == "/Users/me/x");
    CHECK(windows_target_to_mac("Home/a/ln", u"\\Macintosh HD\\etc", roots, 3, m));
    CHECK(m == "/etc");
    CHECK(!windows_target_to_mac("Home/ln", u"..\\..\\x", roots, 3, m));
    CHECK(!windows_target_to_mac("Home/ln", u"\\Nope\\x", roots, 3, m));
    CHECK(!windows_target_to_mac("Home/ln", u"C:\\Windows", roots, 0, m));
}

TEST(config_defaults_and_parse) {
    std::vector<std::string> errs;
    ServiceConfig d = parse_service_config("", errs);
    CHECK(errs.empty());
    CHECK(d == ServiceConfig{});
    CHECK(d.mount == "M:" && d.home && !d.disk && !d.read_only && d.hide_mac_files && d.enabled);

    const char* text =
        "\xEF\xBB\xBF# comment\r\n"
        "enabled=0\r\n"
        "mount=x   # drive\n"
        "home=1                         # the Mac user's home\n"
        "disk=1\n"
        "read_only=0\n"
        "folder=Projects|/Users/Shared/Projects|rw   # extra\n"
        "folder=Hash|/Users/Shared/a #b|ro\n"
        "hide_mac_files=0\n"
        "user=jdoe\n";
    ServiceConfig c = parse_service_config(text, errs);
    CHECK(errs.empty());
    for (auto& e : errs) std::fprintf(stderr, "    %s\n", e.c_str());
    CHECK(!c.enabled);
    CHECK(c.mount == "X:");
    CHECK(c.disk && c.home && !c.hide_mac_files);
    CHECK(c.user == "jdoe");
    CHECK(c.folders.size() == 2);
    if (c.folders.size() == 2) {
        CHECK(c.folders[0].name == "Projects" && c.folders[0].mac_path == "/Users/Shared/Projects" && !c.folders[0].read_only);
        CHECK(c.folders[1].mac_path == "/Users/Shared/a #b" && c.folders[1].read_only);
    }
    auto names = export_names(c);
    CHECK(names.size() == 4 && names[0] == "Home" && names[1] == "Macintosh HD" && names[3] == "Hash");

    // round trip through the file format
    std::vector<std::string> e2;
    ServiceConfig c2 = parse_service_config(format_service_config(c), e2);
    CHECK(e2.empty());
    CHECK(c2 == c);
}

TEST(config_errors_are_local) {
    std::vector<std::string> errs;
    ServiceConfig c = parse_service_config(
        "home=2\nmount=C:\nmount=Q\nfolder=bad\nfolder=Home|/x|rw\nfolder=a|rel|rw\nfolder=b|/x|rx\nnokey\nzzz=1\nuser=a b\n", errs);
    CHECK_EQ(errs.size(), 9u);
    CHECK(c.home);              // the bad line left the default
    CHECK(c.mount == "Q:");     // C: refused, Q accepted
    CHECK(c.folders.empty());
    CHECK(c.user.empty());
}

TEST(mount_normalization) {
    CHECK(normalize_mount("m") == "M:");
    CHECK(normalize_mount("m:\\") == "M:");
    CHECK(normalize_mount("C:").empty());
    CHECK(normalize_mount("D:\\Mac\\") == "D:\\Mac");
    CHECK(normalize_mount("relative").empty());
    CHECK(normalize_mount("D:\\a*b").empty());
    CHECK(mount_is_drive("M:") && !mount_is_drive("D:\\Mac"));
}

TEST(guest_text_is_stable_and_parsed_by_the_mac) {
    ServiceConfig c;
    c.mount = "Z:";              // Windows-only keys do not reach the Mac...
    c.hide_mac_files = false;
    ServiceConfig c2 = c;
    c2.mount = "Y:";
    CHECK(guest_config_text(c) == guest_config_text(c2));   // ...so a remount does not restart the Mac side
    CHECK(guest_config_text(c) == "home=1\ndisk=0\nread_only=0\n");

    // The Mac daemon accepts what Windows sends, and names the exports as export_names() says.
    std::vector<std::string> errs;
    ServiceConfig full = parse_service_config("disk=1\nfolder=Proj|/Users/Shared/Proj|ro\nuser=jdoe\nread_only=1\n", errs);
    CHECK(errs.empty());
    const std::string text = guest_config_text(full);
    macfs_export ex[16];
    char user[80], err[200];
    const int n = macfs_parse_config(text.c_str(), "/Users/jdoe", ex, 16, user, sizeof user, err, sizeof err);
    CHECK_EQ(n, 3);
    auto names = export_names(full);
    for (int i = 0; i < n && i < (int)names.size(); ++i) CHECK(names[i] == ex[i].name);
    CHECK(std::string(user) == "jdoe");
    for (int i = 0; i < n; ++i) CHECK(ex[i].read_only);
    // and the full file too (the Mac ignores the Windows-only keys)
    CHECK(macfs_parse_config(format_service_config(full).c_str(), "/Users/jdoe", ex, 16, user, sizeof user, err, sizeof err) == 3);
}

TEST_MAIN()
