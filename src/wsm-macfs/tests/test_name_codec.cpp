// Name mapping between Mac names (UTF-8) and Windows names (UTF-16): escapes, canonical decoding, reserved names,
// paths, metadata names, case folding.
#include "test_util.hpp"
#include "wsm/macfs/name_codec.hpp"

#include <random>

using namespace wsm::macfs;

namespace {
std::u16string U(const char* s) { std::u16string o; utf8_to_utf16(s, o); return o; }
std::string A(std::u16string_view s) { std::string o; utf16_to_utf8(s, o); return o; }
bool round_trips(const std::string& mac) {
    auto w = mac_to_windows(mac);
    if (!w) return false;
    auto back = windows_to_mac(*w);
    return back && *back == mac;
}
// A Windows name must not contain forbidden characters, end in '.' or ' ', or be a reserved device name.
bool legal_windows(const std::u16string& w) {
    if (w.empty()) return false;
    for (char16_t c : w) {
        if (c < 0x20 || c == 0x7F) return false;
        if (c == u'<' || c == u'>' || c == u':' || c == u'"' || c == u'|' || c == u'?' || c == u'*' || c == u'\\' || c == u'/')
            return false;
    }
    if (w.back() == u'.' || w.back() == u' ') return false;
    return !is_reserved_device_name(w);
}
}  // namespace

TEST(utf_conversions) {
    std::u16string w;
    std::string s;
    CHECK(utf8_to_utf16("h\xC3\xA9llo \xF0\x9F\x98\x80", w));
    CHECK(w.size() == 8);   // é is one unit, the emoji two
    CHECK(utf16_to_utf8(w, s));
    CHECK(s == "h\xC3\xA9llo \xF0\x9F\x98\x80");
    CHECK(!utf8_to_utf16("\xC3", w));            // truncated
    CHECK(!utf8_to_utf16("\xC0\xAF", w));        // overlong '/'
    CHECK(!utf8_to_utf16("\xED\xA0\x80", w));    // encoded surrogate
    CHECK(!utf8_to_utf16(std::string_view("a\0b", 3), w));
    const char16_t lone[] = {u'a', 0xD800, 0};
    CHECK(!utf16_to_utf8(lone, s));
}

TEST(escapes) {
    CHECK(*mac_to_windows("plain.txt") == u"plain.txt");
    CHECK(*mac_to_windows("a:b") == U("a\xEF\xBC\x85" "3Ab"));
    CHECK(*mac_to_windows("notes.") == U("notes\xEF\xBC\x85" "2E"));
    CHECK(*mac_to_windows("x ") == U("x\xEF\xBC\x85" "20"));
    CHECK(*mac_to_windows("q?*") == U("q\xEF\xBC\x85" "3F\xEF\xBC\x85" "2A"));
    CHECK(*mac_to_windows("back\\slash") == U("back\xEF\xBC\x85" "5Cslash"));
    CHECK(*mac_to_windows("\xEF\xBC\x85") == U("\xEF\xBC\x85\xEF\xBC\x85"));   // a literal U+FF05 is doubled
    CHECK(*mac_to_windows("tab\tx") == U("tab\xEF\xBC\x85" "09x"));
    // reserved device names, with and without an extension, any case
    for (const char* n : {"CON", "con", "Prn", "aux.txt", "NUL", "com1", "LPT9.log", "conin$", "CONOUT$"}) {
        auto w = mac_to_windows(n);
        CHECK(w && legal_windows(*w) && (*w)[0] == kEscape);
        CHECK(round_trips(n));
    }
    for (const char* n : {"CONSOLE", "com0", "com10", "lpt", "auxiliary.txt"}) CHECK(*mac_to_windows(n) == U(n));
}

TEST(canonical_decoding_only) {
    std::string e = "\xEF\xBC\x85";
    CHECK(!windows_to_mac(U((e + "41").c_str())));      // an escape of a character that needs none ("A")
    CHECK(!windows_to_mac(U((e + "3a").c_str())));      // lower-case hex
    CHECK(!windows_to_mac(U((e + "3").c_str())));       // truncated
    CHECK(!windows_to_mac(U((e + "ZZ").c_str())));      // not hex
    CHECK(!windows_to_mac(U(e.c_str())));               // a lone escape
    CHECK(!windows_to_mac(U((e + "2F").c_str())));      // '/' can never be part of a Mac name
    CHECK(!windows_to_mac(U((e + "00").c_str())));
    CHECK(!windows_to_mac(u""));
    CHECK(!windows_to_mac(u"."));
    CHECK(!windows_to_mac(u".."));
    CHECK(*windows_to_mac(U(("a" + e + "3Ab").c_str())) == "a:b");
    CHECK(*windows_to_mac(U(("dot" + e + "2E").c_str())) == "dot.");
    // a trailing dot written from Windows directly never reaches here (Windows strips it); a middle one is literal
    CHECK(*windows_to_mac(u"a.b") == "a.b");
}

TEST(round_trip_fuzz) {
    std::mt19937 rng(42);
    const char32_t pool[] = {U'a', U'Z', U'.', U' ', U':', U'?', U'*', U'"', U'<', U'>', U'|', U'\\', 0x01, 0x1F, 0x7F,
                             0xFF05, 0xE9, 0x4E2D, 0x1F600, U'C', U'O', U'N', U'1', U'$', U'%'};
    int n_ok = 0;
    for (int i = 0; i < 20000; ++i) {
        std::u32string s;
        const int len = 1 + rng() % 12;
        for (int k = 0; k < len; ++k) s += pool[rng() % (sizeof pool / sizeof pool[0])];
        std::string mac;
        for (char32_t c : s) {   // UTF-8 encode
            if (c < 0x80) mac += char(c);
            else if (c < 0x800) { mac += char(0xC0 | (c >> 6)); mac += char(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) { mac += char(0xE0 | (c >> 12)); mac += char(0x80 | ((c >> 6) & 0x3F)); mac += char(0x80 | (c & 0x3F)); }
            else { mac += char(0xF0 | (c >> 18)); mac += char(0x80 | ((c >> 12) & 0x3F)); mac += char(0x80 | ((c >> 6) & 0x3F)); mac += char(0x80 | (c & 0x3F)); }
        }
        if (mac == "." || mac == "..") continue;
        auto w = mac_to_windows(mac);
        if (!w) { t::fail(__FILE__, __LINE__, "not shown: " + mac); continue; }
        if (!legal_windows(*w)) t::fail(__FILE__, __LINE__, "illegal Windows name for: " + mac + " -> " + A(*w));
        auto back = windows_to_mac(*w);
        if (!back || *back != mac) t::fail(__FILE__, __LINE__, "round trip: " + mac);
        else ++n_ok;
    }
    CHECK(n_ok > 19000);
}

TEST(invalid_mac_names_hidden) {
    CHECK(!mac_to_windows("bad\xFF"));
    CHECK(!mac_to_windows(std::string_view("a\0b", 3)));
    CHECK(!mac_to_windows(""));
}

TEST(paths) {
    CHECK(*windows_path_to_mac(u"\\") == "");
    CHECK(*windows_path_to_mac(u"") == "");
    CHECK(*windows_path_to_mac(u"\\Home\\Documents\\a.txt") == "Home/Documents/a.txt");
    CHECK(*windows_path_to_mac(u"Home\\x") == "Home/x");
    CHECK(*windows_path_to_mac(U("\\Home\\a\xEF\xBC\x85" "3Ab")) == "Home/a:b");
    CHECK(!windows_path_to_mac(u"\\Home\\..\\etc"));
    CHECK(!windows_path_to_mac(u"\\Home\\.\\x"));
    CHECK(*windows_path_to_mac(u"\\Home\\a/b") == "Home/a/b");   // "/" is a separator too
    CHECK(!windows_path_to_mac(U("\\Home\\\xEF\xBC\x85" "41")));
    CHECK(*mac_path_to_windows("") == u"\\");
    CHECK(*mac_path_to_windows("Home/a:b/c") == U("\\Home\\a\xEF\xBC\x85" "3Ab\\c"));
    CHECK(!mac_path_to_windows("Home/bad\xFF"));
    for (const char* p : {"Home", "Home/x y/z.", "Macintosh HD/Users/u/CON/aux.c", "Home/\xE4\xB8\xAD\xE6\x96\x87"}) {
        auto w = mac_path_to_windows(p);
        CHECK(w && *windows_path_to_mac(*w) == p);
    }
}

TEST(metadata_names) {
    for (const char* n : {".DS_Store", "._foo", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems",
                          ".DocumentRevisions-V100"})
        CHECK(is_mac_metadata(n));
    for (const char* n : {".bashrc", "DS_Store", "_foo", ".git", "Icon"}) {
        if (is_mac_metadata(n)) t::fail(__FILE__, __LINE__, std::string("not metadata: ") + n);
    }
}

TEST(fold_keys) {
    CHECK(fold_key(u"ReadMe.TXT") == fold_key(u"readme.txt"));
    CHECK(fold_key(U("\xC3\x89t\xC3\xA9")) == fold_key(U("\xC3\xA9T\xC3\x89")));        // Été / éTÉ
    CHECK(fold_key(U("\xD0\x9F\xD1\x80\xD0\xB8")) == fold_key(U("\xD0\xBF\xD0\xA0\xD0\x98")));   // Cyrillic
    CHECK(fold_key(u"a") != fold_key(u"b"));
    CHECK(fold_key_utf8("Home/Docs/A.txt") == fold_key_utf8("home/docs/a.TXT"));
    CHECK(fold_key_utf8("Home/\xC3\x89") == fold_key_utf8("HOME/\xC3\xA9"));
    CHECK(fold_key_utf8("Home/a") != fold_key_utf8("Home/b"));
}

TEST_MAIN()
