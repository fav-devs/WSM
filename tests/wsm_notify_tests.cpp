#include "wsm/link_rules.hpp"
#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"
#include <iostream>

using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string line_for(const std::string& json) { return nt::b64_encode_str(json); }

int main() {
    // ---- mini json
    { mj::Value v;
      CHECK(mj::parse("{\"a\":[1,2,{\"b\":\"x\\u00e9\\ud83d\\ude00\"}],\"t\":true,\"n\":null}", v));
      CHECK(v.get("a") && v.get("a")->a.size() == 3 && v.get("a")->a[2].str("b") == "x\xC3\xA9\xF0\x9F\x98\x80");
      CHECK(v.boolean("t", false));
      CHECK(!mj::parse("{\"a\":1} x", v)); CHECK(!mj::parse("{\"a\":", v)); CHECK(!mj::parse("", v)); CHECK(!mj::parse("{'a':1}", v));
      std::string deep(100, '['); CHECK(!mj::parse(deep, v));
      CHECK(mj::quote("a\"b\\\n") == "\"a\\\"b\\\\\\n\""); }

    // ---- base64
    { std::string o; CHECK(nt::b64_decode_strict("Zm9vYmFy", o) && o == "foobar"); CHECK(nt::b64_decode_strict("Zg==", o) && o == "f");
      CHECK(!nt::b64_decode_strict("Zg==x", o)); CHECK(!nt::b64_decode_strict("Z*g=", o));
      CHECK(nt::b64_encode_str("\xC3\xA9") == "w6k="); }

    // ---- parse N lines
    nt::Notification n; std::string err;
    CHECK(nt::parse_notify_line(line_for("{\"id\":\"1\",\"bundle\":\"com.apple.MobileSMS\",\"app\":\"Messages\",\"title\":\"Ann\",\"body\":\"hi\\nthere\",\"time_iso\":\"2026-01-01T00:00:00Z\"}"), n, err));
    CHECK(n.id == "1" && n.app == "Messages" && n.title == "Ann" && n.body == "hi there" && n.icon_png.empty());
    CHECK(!nt::parse_notify_line("!!!", n, err) && err == "bad base64");
    CHECK(!nt::parse_notify_line(line_for("[1]"), n, err));
    CHECK(!nt::parse_notify_line(line_for("{\"id\":\"1\"}"), n, err) && err == "empty notification");
    CHECK(!nt::parse_notify_line(line_for("{\"title\":\"x\"}"), n, err) && err == "missing id");
    CHECK(!nt::parse_notify_line(std::string(nt::kMaxLineBytes + 1, 'A'), n, err));
    { std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + "data";
      CHECK(nt::parse_notify_line(line_for("{\"id\":\"2\",\"title\":\"t\",\"icon_png_b64\":\"" + nt::b64_encode_str(png) + "\"}"), n, err) && n.icon_png == png);
      CHECK(nt::parse_notify_line(line_for("{\"id\":\"3\",\"title\":\"t\",\"icon_png_b64\":\"" + nt::b64_encode_str("not a png") + "\"}"), n, err) && n.icon_png.empty()); }
    CHECK(nt::clip("a\x01" "b\n" "c") == "ab c");
    CHECK(nt::clip("\xC3\xA9\xC3\xA9", 3) == "\xC3\xA9");           // never splits a UTF-8 sequence

    // ---- settings round trip, defaults
    nt::Settings s;
    CHECK(!s.enabled);
    { nt::Settings t;
      CHECK(nt::settings_from_json("{\"enabled\":true,\"rate_per_minute\":9999,\"apps\":[{\"bundle\":\"a.b\",\"mode\":\"mute\"},{\"bundle\":\"a.b\",\"mode\":\"silent\"},{\"bundle\":\"\"},{\"bundle\":\"c.d\",\"mode\":\"silent\"}]}", s, t));
      CHECK(t.enabled && t.rate_per_minute == 120 && t.apps.size() == 2 && t.apps[1].mode == nt::AppMode::Silent);
      nt::Settings u; CHECK(nt::settings_from_json(nt::settings_to_json(t), s, u)); CHECK(u == t);
      CHECK(!nt::settings_from_json("nope", s, u)); }

    // ---- gate: disabled, mute, silent, dedupe, rate limit, focus assist
    { nt::Gate g; nt::Settings st; nt::Notification x; x.id = "a"; x.bundle = "b.one"; x.title = "t";
      CHECK(g.decide(st, x, 0, false) == nt::Verdict::Disabled);
      st.enabled = true;
      CHECK(g.decide(st, x, 0, false) == nt::Verdict::Show);
      CHECK(g.decide(st, x, 1, false) == nt::Verdict::Duplicate);
      st.apps = {{"b.two", nt::AppMode::Mute}, {"b.three", nt::AppMode::Silent}};
      nt::Notification y = x; y.id = "b"; y.bundle = "b.two"; CHECK(g.decide(st, y, 2, false) == nt::Verdict::Muted);
      y.id = "c"; y.bundle = "b.three"; CHECK(g.decide(st, y, 3, false) == nt::Verdict::ShowSilent);
      y.id = "d"; y.bundle = "b.one"; CHECK(g.decide(st, y, 4, true) == nt::Verdict::FocusAssist);
      st.respect_focus_assist = false; y.id = "e"; CHECK(g.decide(st, y, 5, true) == nt::Verdict::Show); }
    { nt::Gate g; nt::Settings st; st.enabled = true; st.rate_per_app_per_minute = 3; st.rate_per_minute = 5;
      nt::Notification x; x.bundle = "app"; x.title = "t"; int shown = 0;
      for (int i = 0; i < 10; ++i) { x.id = "i" + std::to_string(i); if (nt::is_shown(g.decide(st, x, 1000 + i, false))) ++shown; }
      CHECK(shown == 3);
      x.id = "later"; CHECK(g.decide(st, x, 1000 + 61000, false) == nt::Verdict::Show);           // window slid
      for (int i = 0; i < 4; ++i) { nt::Notification o; o.id = "o" + std::to_string(i); o.bundle = "o" + std::to_string(i); o.title = "t"; g.decide(st, o, 70000, false); }
      nt::Notification o; o.id = "oz"; o.bundle = "zz"; o.title = "t"; CHECK(g.decide(st, o, 70001, false) == nt::Verdict::RateLimited); }
    { nt::Gate g; nt::Settings st; st.enabled = true; nt::Notification x; x.bundle = "a"; x.title = "t";
      for (int i = 0; i < 600; ++i) { x.id = std::to_string(i); g.decide(st, x, i * 60000LL, false); }
      x.id = "0"; CHECK(g.decide(st, x, 700 * 60000LL, false) == nt::Verdict::Show);   // forgotten after 512 newer ids
      x.id = "599"; CHECK(g.decide(st, x, 701 * 60000LL, false) == nt::Verdict::Duplicate); }

    // ---- toast text and click uri
    { nt::Settings st; nt::Notification x; x.app = "Messages"; x.title = "Ann"; x.subtitle = "Lunch"; x.body = "12:30?";
      auto t = nt::toast_text(st, x); CHECK(t.title == "Ann" && t.line2 == "Lunch" && t.line3 == "12:30?");
      st.show_body = false; t = nt::toast_text(st, x); CHECK(t.title == "Messages" && t.line2 == "New notification" && t.line3.empty());
      CHECK(nt::click_uri("com.apple.Safari") == "wsm-app:com.apple.Safari"); CHECK(nt::click_uri("a b").empty());
      std::string b; CHECK(nt::parse_click_uri("wsm-app:com.apple.Safari", b) && b == "com.apple.Safari"); CHECK(nt::parse_click_uri("wsm-app://com.x/", b) && b == "com.x");
      CHECK(!nt::parse_click_uri("wsm-app:..\\evil", b)); CHECK(!nt::parse_click_uri("http://x", b));
      CHECK(nt::ack_command("9") == "NOTIFY_ACK 9"); }

    // ---- url allowlist
    using lk::UrlCheck; lk::ParsedUrl pu;
    CHECK(lk::check_url("https://GitHub.com:443/a?b#c", &pu) == UrlCheck::Ok && pu.host == "github.com" && pu.scheme == "https");
    CHECK(lk::check_url("  http://x.test/a \n") == UrlCheck::Ok);
    CHECK(lk::check_url("mailto:a@b.c") == UrlCheck::Ok); CHECK(lk::check_url("tel:+123") == UrlCheck::Ok);
    CHECK(lk::check_url("file:///C:/Windows/system32/calc.exe") == UrlCheck::BadScheme);
    CHECK(lk::check_url("javascript:alert(1)") == UrlCheck::BadScheme);
    CHECK(lk::check_url("ms-settings:network") == UrlCheck::BadScheme); CHECK(lk::check_url("vscode://x") == UrlCheck::BadScheme);
    CHECK(lk::check_url("\\\\evil\\share\\a.exe") == UrlCheck::Unc); CHECK(lk::check_url("//evil/share") == UrlCheck::Unc);
    CHECK(lk::check_url("https://evil.test\\@good.test") == UrlCheck::BadChars);
    CHECK(lk::check_url("https://good.test@evil.test/") == UrlCheck::NoHost);
    CHECK(lk::check_url("https:///nohost") == UrlCheck::NoHost); CHECK(lk::check_url("https:example.com") == UrlCheck::NoHost);
    CHECK(lk::check_url("") == UrlCheck::Empty); CHECK(lk::check_url("   ") == UrlCheck::Empty);
    CHECK(lk::check_url("https://a.test/" + std::string(2100, 'x')) == UrlCheck::TooLong);
    CHECK(lk::check_url("https://a.test/a b") == UrlCheck::BadChars); CHECK(lk::check_url("https://a.test/\x01") == UrlCheck::BadChars);
    CHECK(lk::check_url("HTTPS://A.TEST/", &pu) == UrlCheck::Ok && pu.normalized == "https://A.TEST/");

    // ---- routing
    { lk::LinkSettings ls; lk::LinkSettings out;
      CHECK(lk::link_settings_from_json("{\"rules\":[{\"match\":\"github.com\",\"target\":\"mac\"},{\"match\":\"bad host\",\"target\":\"mac\"},{\"match\":\"*.corp.test\",\"target\":\"windows\"},{\"match\":\"x.y\",\"target\":\"other\"}],\"default\":\"mac\"}", ls, out));
      CHECK(out.rules.size() == 2 && out.def == lk::Target::Mac);
      auto h = [&](const char* u) { lk::ParsedUrl p; lk::check_url(u, &p); return lk::route(out, p); };
      CHECK(h("https://github.com/x") == lk::Target::Mac); CHECK(h("https://gist.github.com/x") == lk::Target::Mac);
      CHECK(h("https://notgithub.com/") == lk::Target::Mac /* default */); CHECK(h("https://a.corp.test/") == lk::Target::Windows);
      CHECK(h("https://corp.test/") == lk::Target::Mac /* *. needs a subdomain; default */);
      CHECK(lk::host_matches("=a.com", "a.com") && !lk::host_matches("=a.com", "b.a.com")); CHECK(!lk::host_matches("a.com", "evila.com"));
      lk::LinkSettings rt; CHECK(lk::link_settings_from_json(lk::link_settings_to_json(out), ls, rt)); CHECK(rt == out);
      CHECK(!lk::link_settings_from_json("[", ls, rt)); }

    // ---- gate: loop guard, rate, ask, disabled
    { lk::OpenGate g; lk::LinkSettings ls; ls.mac_to_windows = true; ls.ask_first = {"bank.test"};
      using lk::Direction; using lk::OpenVerdict;
      CHECK(g.decide(ls, Direction::MacToWindows, "javascript:x", 0) == OpenVerdict::Refused);
      CHECK(g.decide(ls, Direction::MacToWindows, "https://a.test/", 0) == OpenVerdict::Open);
      CHECK(g.decide(ls, Direction::MacToWindows, "https://a.test/", 500) == OpenVerdict::Loop);        // double fire
      CHECK(g.decide(ls, Direction::WindowsToMac, "https://a.test/", 5000) == OpenVerdict::Loop);       // bounced back
      CHECK(g.decide(ls, Direction::MacToWindows, "https://a.test/", 5000) == OpenVerdict::Open);       // same direction again, later: fine
      CHECK(g.decide(ls, Direction::MacToWindows, "https://bank.test/", 6000) == OpenVerdict::Ask);
      CHECK(g.decide(ls, Direction::WindowsToMac, "https://bank.test/", 6000) == OpenVerdict::Open);    // ask applies to Mac->Windows only
      lk::OpenGate r; int opened = 0;
      for (int i = 0; i < 30; ++i) if (r.decide(ls, Direction::MacToWindows, "https://s" + std::to_string(i) + ".test/", 1000 + i * 100) == OpenVerdict::Open) ++opened;
      CHECK(opened == lk::OpenGate::kPerMinute);
      lk::LinkSettings off; CHECK(lk::OpenGate().decide(off, Direction::MacToWindows, "https://a.test/", 0) == OpenVerdict::Disabled); }

    // ---- wire helpers
    { std::string u; CHECK(lk::parse_url_line(nt::b64_encode_str("https://a.test/"), u) && u == "https://a.test/"); CHECK(!lk::parse_url_line("", u));
      CHECK(lk::openurl_command("https://a.test/") == "OPENURL " + nt::b64_encode_str("https://a.test/"));
      CHECK(lk::parse_open_protocol("wsm-open:" + lk::percent_encode("https://a.test/x?y=1"), u) && u == "https://a.test/x?y=1");
      CHECK(lk::parse_open_protocol("wsm-open://https%3A%2F%2Fa.test%2F", u) && u == "https://a.test/");
      CHECK(!lk::parse_open_protocol("http://a", u)); CHECK(lk::percent_decode("a%2") == "a%2"); }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "notifications, link rules, url allowlist and gates verified.\n";
}
