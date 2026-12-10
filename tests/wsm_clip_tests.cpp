// Clipboard images and rich text, host model (src/wsm-runtime/include/wsm/clip_model.hpp): the
// B/CLIP document, CF_HTML both ways, DIB checks, which formats go to the Mac. Pure: runs anywhere.
#include "wsm/clip_model.hpp"
#include <iostream>
using namespace wsm::runtime;
using namespace wsm::runtime::clip;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string le32(uint32_t v) { std::string s(4, '\0'); for (int i = 0; i < 4; ++i) s[i] = static_cast<char>(v >> (8 * i)); return s; }
static std::string le16(uint32_t v) { return le32(v).substr(0, 2); }
// A 40-byte-header DIB, BI_RGB, with the pixel bytes it needs.
static std::string dib(int32_t w, int32_t h, int bpp, uint32_t used = 0, uint32_t comp = 0, size_t extra = 0) {
    std::string s = le32(40) + le32(static_cast<uint32_t>(w)) + le32(static_cast<uint32_t>(h)) + le16(1) + le16(bpp) + le32(comp) +
                    le32(0) + le32(2835) + le32(2835) + le32(used) + le32(0);
    const uint64_t colors = used ? used : (bpp <= 8 ? (1u << bpp) : 0);
    const uint64_t rows = h < 0 ? -static_cast<int64_t>(h) : h, stride = ((static_cast<uint64_t>(w) * bpp + 31) / 32) * 4;
    s += std::string(static_cast<size_t>((comp == 3 ? 12 : 0) + colors * 4 + stride * rows + extra), '\x01');
    return s;
}
static const std::string kPng = std::string("\x89PNG\r\n\x1a\n", 8) + "IHDR....";

int main() {
    // Types and ids.
    {
        CHECK(std::string(type_name(Type::Dib)) == "dib" && type_from_name("html") == Type::Html && !type_from_name("HTML"));
        CHECK(!type_from_name("../png") && !type_from_name(""));
        CHECK(type_max(Type::Txt) == kMaxTxt && type_max(Type::Png) == kMaxItem);
        CHECK(id_valid("m1712345678901-3") && id_valid("a.b_c") && !id_valid("") && !id_valid("..") && !id_valid("a/b") &&
              !id_valid(std::string(65, 'a')) && !id_valid("a b"));
        CHECK(make_id('w', 1700, 4) == "w1700-4" && id_valid(make_id('w', 1700, 4)) && make_id('w', -5, 0) == "w0-0");
    }
    // The document: same JSON as the guest writes (tests/guest/test_clip.c).
    {
        Doc d{"c17-1", {{Type::Txt, 5}, {Type::Html, 40}}};
        CHECK(doc_json(d) == "{\"v\":1,\"id\":\"c17-1\",\"items\":[{\"type\":\"txt\",\"bytes\":5},{\"type\":\"html\",\"bytes\":40}]}");
        auto p = parse_doc(doc_json(d));
        CHECK(p && p->id == "c17-1" && p->items.size() == 2 && p->items[1].type == Type::Html && p->items[1].bytes == 40);
        CHECK(p && p->has(Type::Txt) && !p->has(Type::Png));
        auto o = parse_offer(nt::b64_encode_str(doc_json(d)));
        CHECK(o && o->id == "c17-1");
        CHECK(!parse_offer("not base64!") && !parse_offer(nt::b64_encode_str("{}")));
        const char* bad[] = {
            "{\"v\":2,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}",
            "{\"v\":1,\"id\":\"a/b\",\"items\":[{\"type\":\"png\",\"bytes\":1}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"exe\",\"bytes\":1}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1.5}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":0}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"txt\",\"bytes\":5000000}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[{\"type\":\"png\",\"bytes\":1},{\"type\":\"png\",\"bytes\":1}]}",
            "{\"v\":1,\"id\":\"a\",\"items\":[\"png\"]}",
            "[]",
        };
        for (auto* b : bad) CHECK(!parse_doc(b));
        CHECK(!parse_doc(std::string(kMaxJson + 1, ' ')));

        const std::string cmd = clip_command(d);
        CHECK(cmd.rfind("CLIP ", 0) == 0);
        std::string js;
        CHECK(nt::b64_decode_strict(cmd.substr(5), js) && js == doc_json(d));
        for (unsigned char c : cmd) CHECK(std::isalnum(c) || c == '+' || c == '/' || c == '=' || c == ' ' || c == 'C');
        CHECK(clip_command(Doc{"../x", {{Type::Png, 1}}}).empty());
        CHECK(remote_offer_path("m1-1", Type::Png) == "Library/Caches/WSM/clip/m1-1.png");
        CHECK(remote_in_path("w1-1", Type::Dib) == "Library/Caches/WSM/clip-in/w1-1.dib");
    }
    // CF_HTML: wrap, then extract (round trip), with offsets that point at the right bytes.
    {
        const std::string frag = "<b>caf\xc3\xa9</b> & <i>x</i>";
        const std::string cf = cf_html_wrap(frag);
        CHECK(cf.rfind("Version:0.9\r\nStartHTML:", 0) == 0);
        auto num = [&](const std::string& key) { size_t p = cf.find(key + ":"); return std::stoul(cf.substr(p + key.size() + 1, 10)); };
        const size_t sh = num("StartHTML"), eh = num("EndHTML"), sf = num("StartFragment"), ef = num("EndFragment");
        CHECK(eh == cf.size() && cf.compare(sh, 12, "<html><body>") == 0);
        CHECK(cf.substr(sf, ef - sf) == frag);
        CHECK(cf.compare(sf - 20, 20, "<!--StartFragment-->") == 0 && cf.compare(ef, 18, "<!--EndFragment-->") == 0);
        auto back = cf_html_extract(cf);
        CHECK(back && back->find(frag) != std::string::npos && back->rfind("<meta charset=\"utf-8\"><html><body>", 0) == 0);

        // A whole document keeps its head; the fragment is the body.
        const std::string doc = "<html><head><meta charset=\"utf-8\"><style>b{}</style></head><BODY class=x>hi <b>there</b></BODY></html>";
        const std::string cf2 = cf_html_wrap(doc);
        auto back2 = cf_html_extract(cf2);
        CHECK(back2 && back2->find("<style>b{}</style>") != std::string::npos && back2->rfind("<html><head>", 0) == 0);
        const size_t sf2 = std::stoul(cf2.substr(cf2.find("StartFragment:") + 14, 10)), ef2 = std::stoul(cf2.substr(cf2.find("EndFragment:") + 12, 10));
        CHECK(cf2.substr(sf2, ef2 - sf2) == "hi <b>there</b>");

        // What browsers put on the clipboard (Chrome: no trailing CRLF, offsets exact; Word: NUL at the end).
        std::string chrome = "Version:0.9\r\nStartHTML:0000000105\r\nEndHTML:0000000199\r\nStartFragment:0000000141\r\nEndFragment:0000000163\r\n";
        CHECK(chrome.size() == 105);
        chrome += "<html>\r\n<body>\r\n<!--StartFragment--><span>Hello world</span><!--EndFragment-->\r\n</body>\r\n</html>";
        chrome.append(1, '\0');
        auto c = cf_html_extract(chrome);
        CHECK(c && c->find("<span>Hello world</span>") != std::string::npos && c->find('\0') == std::string::npos);
        // StartHTML -1 (no context): the fragment.
        std::string frag_only = "Version:1.0\r\nStartHTML:-1\r\nEndHTML:-1\r\nStartFragment:0000000089\r\nEndFragment:0000000098\r\n";
        CHECK(frag_only.size() == 89);
        frag_only += "<p>hi</p>!";
        auto f = cf_html_extract(frag_only);
        CHECK(f && *f == "<meta charset=\"utf-8\"><p>hi</p>");   // the "!" after EndFragment is left out
        CHECK(!cf_html_extract("") && !cf_html_extract("<p>no header</p>") &&
              !cf_html_extract("Version:0.9\r\nStartHTML:0000000050\r\nEndHTML:0000000040\r\n<p>"));
        // An offset past the end is clamped, not trusted.
        auto clamp = cf_html_extract("Version:0.9\r\nStartHTML:0000000052\r\nEndHTML:0000099999\r\n<p>x</p>");
        CHECK(clamp && clamp->find("<p>x</p>") != std::string::npos);
        // A key inside the markup is not a header.
        CHECK(!cf_html_extract("Version:0.9\r\n<p>\nStartHTML:0000000000\nEndHTML:0000000005</p>"));
    }
    // DIBs.
    {
        CHECK(dib_bits_offset(dib(2, 2, 32)) == 40);
        CHECK(dib_bits_offset(dib(2, -2, 24)) == 40);
        CHECK(dib_bits_offset(dib(3, 2, 8)) == 40 + 1024);
        CHECK(dib_bits_offset(dib(3, 2, 8, 16)) == 40 + 64);
        CHECK(dib_bits_offset(dib(1, 1, 32, 0, 3)) == 52);
        CHECK(dib_bits_offset(dib(1, 1, 24, 0, 3)) == 0);           // bitfields need 16/32 bpp
        CHECK(dib_bits_offset(dib(1, 1, 32, 0, 4)) == 0);           // BI_JPEG
        CHECK(dib_bits_offset(dib(0, 1, 32)) == 0 && dib_bits_offset(dib(1, 0, 32)) == 0);
        CHECK(dib_bits_offset(dib(2, 2, 12)) == 0);
        CHECK(dib_bits_offset(dib(2, 2, 8, 300)) == 0);
        std::string short_by_one = dib(2, 2, 32);
        short_by_one.pop_back();
        CHECK(dib_bits_offset(short_by_one) == 0);
        std::string v5 = dib(2, 2, 32);
        v5.replace(0, 4, le32(124));
        v5.insert(40, std::string(84, '\0'));
        CHECK(dib_bits_offset(v5) == 124);
        CHECK(dib_bits_offset("") == 0 && dib_bits_offset(std::string(39, '\0')) == 0);
        CHECK(png_signature(kPng) && !png_signature("\x89PNG") && !png_signature("GIF89a....."));
        CHECK(rtf_signature("{\\rtf1\\ansi x}") && !rtf_signature("{\\rt"));
    }
    // Windows -> Mac: what goes.
    {
        WinClip text_only;
        text_only.has_text = true; text_only.text = "hello";
        CHECK(!plan_to_mac(text_only, "w1-1"));                    // the text path covers it

        WinClip browser;
        browser.has_text = true; browser.text = std::string("hello\0", 6);
        browser.html_cf = cf_html_wrap("<b>hello</b>");
        auto o = plan_to_mac(browser, "w1-2");
        CHECK(o && o->doc.items.size() == 2 && o->files[0].first == Type::Txt && o->files[0].second == "hello" &&
              o->files[1].first == Type::Html && o->files[1].second.find("<b>hello</b>") != std::string::npos);
        CHECK(o && o->doc.items[1].bytes == o->files[1].second.size());
        CHECK(!plan_to_mac(browser, "../x"));

        WinClip office = browser;                                   // text + HTML + RTF + a bitmap of the selection
        office.rtf = std::string("{\\rtf1 hello}\0", 14);
        office.dib = dib(4, 4, 32);
        o = plan_to_mac(office, "w1-3");
        CHECK(o && o->doc.items.size() == 3 && !o->doc.has(Type::Dib) && o->files[2].second == "{\\rtf1 hello}");
        office.png = kPng;                                           // a real PNG does ride along
        o = plan_to_mac(office, "w1-4");
        CHECK(o && o->doc.has(Type::Png) && !o->doc.has(Type::Dib));

        WinClip shot;                                                // Snipping Tool / Print Screen: bitmap only
        shot.dib = dib(4, 4, 32);
        o = plan_to_mac(shot, "w1-5");
        CHECK(o && o->doc.items.size() == 1 && o->doc.items[0].type == Type::Dib);
        shot.png = kPng;
        o = plan_to_mac(shot, "w1-6");
        CHECK(o && o->doc.items.size() == 1 && o->doc.items[0].type == Type::Png);
        WinClip junk;
        junk.dib = "garbage"; junk.png = "nope"; junk.rtf = "plain"; junk.html_cf = "<b>";
        CHECK(!plan_to_mac(junk, "w1-7"));
    }
    // Mac -> Windows: formats from the fetched files.
    {
        auto w = windows_formats({{Type::Txt, "hi"}, {Type::Html, "<i>hi</i>"}, {Type::Rtf, "{\\rtf1 hi}"}, {Type::Png, kPng}, {Type::Dib, dib(2, 2, 32)}});
        CHECK(w.any() && w.text && *w.text == "hi" && w.html_cf.find("<!--StartFragment--><i>hi</i><!--EndFragment-->") != std::string::npos);
        CHECK(w.rtf == "{\\rtf1 hi}" && w.png == kPng && !w.dib.empty());
        auto bad = windows_formats({{Type::Rtf, "not rtf"}, {Type::Png, "not png"}, {Type::Dib, "x"}, {Type::Txt, ""}});
        CHECK(!bad.any());
    }
    // Repeats.
    {
        std::vector<std::pair<Type, std::string>> a = {{Type::Txt, "ab"}}, b = {{Type::Txt, "a"}, {Type::Txt, "b"}}, c = {{Type::Html, "ab"}};
        CHECK(content_hash(a) != content_hash(b) && content_hash(a) != content_hash(c) && content_hash(a) == content_hash({{Type::Txt, "ab"}}));
        RepeatGuard g;
        CHECK(g.should_send(1) && !g.should_send(1) && g.should_send(2) && g.should_send(1));
        g.reset();
        CHECK(g.should_send(1));
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_clip_tests: ok\n";
    return 0;
}
