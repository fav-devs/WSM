// WSM Companion, host model (src/wsm-runtime/include/wsm/companion_model.hpp): W document, path mapping,
// and the L allowlist. Pure: runs anywhere.
#include "wsm/companion_model.hpp"
#include <iostream>
using namespace wsm::runtime;
using namespace wsm::runtime::companion;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string L(const std::string& kind, const std::string& target) {
    return nt::b64_encode_str("{\"v\":1,\"kind\":" + mj::quote(kind) + ",\"target\":" + mj::quote(target) + "}");
}

int main() {
    const std::string root = "/Users/wsm/Windows";
    const std::vector<std::string> drives = {"C", "D"};
    // Path mapping.
    {
        std::string w, d;
        CHECK(guest_to_windows_path("/Users/wsm/Windows/C/Users/me/a b.txt", root, w, &d) && w == "C:\\Users\\me\\a b.txt" && d == "C");
        CHECK(guest_to_windows_path("/Users/wsm/Windows/d/x", root + "/", w) && w == "D:\\x");
        CHECK(guest_to_windows_path("/Users/wsm/Windows/C", root, w) && w == "C:\\");
        CHECK(guest_to_windows_path("/Users/wsm/Windows/C//Users/", root, w) && w == "C:\\Users");
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/../../etc/passwd", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/Users/./x", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/WindowsX/C/a", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/CD/a", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/1/a", root, w));
        CHECK(!guest_to_windows_path("/etc/passwd", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/a.txt:hidden", root, w));        // alternate data stream
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/evil.exe.", root, w));           // Windows drops the dot
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/evil.exe ", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/con.txt", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/LPT1", root, w));
        CHECK(!guest_to_windows_path("/Users/wsm/Windows/C/a\\..\\b", root, w));
        CHECK(windows_to_guest_path("C:\\Users\\me\\Documents", root) == "/Users/wsm/Windows/C/Users/me/Documents");
        CHECK(windows_to_guest_path("d:\\", root) == "/Users/wsm/Windows/D");
        CHECK(windows_to_guest_path("\\\\server\\share", root).empty());
        std::string back;
        CHECK(guest_to_windows_path(windows_to_guest_path("C:\\Users\\me\\Documents", root), root, back) && back == "C:\\Users\\me\\Documents");
        CHECK(executable_extension("C:\\a\\setup.EXE") && executable_extension("C:\\x.lnk") && executable_extension("C:\\a.ps1"));
        CHECK(!executable_extension("C:\\a\\report.docx") && !executable_extension("C:\\dir.exe\\readme") && !executable_extension("C:\\noext"));
        CHECK(executable_extension("C:\\d\\x.pyz") && executable_extension("C:\\d\\x.PYZW") && executable_extension("C:\\d\\x.ahk") && executable_extension("C:\\d\\x.wsb") && executable_extension("C:\\d\\q.iqy"));
    }
    // W document.
    Snapshot s = stub_snapshot();
    {
        std::string j = w_json(s);
        mj::Value v;
        CHECK(mj::parse(j, v) && v.num("v", 0) == 1);
        CHECK(v.get("folders")->str("documents") == "/Users/wsm/Windows/C/Users/me/Documents");
        CHECK(v.get("folders")->str("mac_outbox") == "/Users/wsm/Windows/C/Users/me/Downloads/From Mac");
        CHECK(v.get("apps")->a.size() == 2 && v.get("windows")->a.size() == 1 && !v.get("truncated"));
        CHECK(j.find("Start Menu") == std::string::npos);                 // launch targets stay on the host
        CHECK(j.find("8wekyb3d8bbwe") == std::string::npos);
        CHECK(v.get("host")->num("guest_cpus", 0) == 6);
        std::string line = w_line(s);
        CHECK(line.rfind("W ", 0) == 0 && line.size() <= kMaxWLine);
        // Huge window lists are cut to fit one host command line.
        Snapshot big = s;
        for (int i = 0; i < 3000; ++i) big.windows.push_back({window_id_for(static_cast<uint64_t>(i + 10)), "", std::string(150, 'x'), static_cast<uint64_t>(i + 10)});
        std::string bl = w_line(big);
        CHECK(bl.size() <= kMaxWLine);
        CHECK(mj::parse(w_json(big), v) && v.boolean("truncated", false));
        CHECK(packaged_aumid_valid("Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"));
        CHECK(packaged_aumid_valid("Microsoft.WindowsTerminal_8wekyb3d8bbwe!App.Preview"));
        CHECK(package_family_of("Microsoft.WindowsCalculator_8wekyb3d8bbwe!App") == "Microsoft.WindowsCalculator_8wekyb3d8bbwe");
        CHECK(!packaged_aumid_valid("C:\\Windows\\notepad.exe") && !packaged_aumid_valid("Microsoft.Windows.Explorer"));
        CHECK(!packaged_aumid_valid("Microsoft.WindowsCalculator_8wekyb3d8bbwe!"));          // no app id
        CHECK(!packaged_aumid_valid("Microsoft.WindowsCalculator_8wekyb3d8bbw!App"));        // 12-char publisher
        CHECK(!packaged_aumid_valid("Microsoft.WindowsCalculator_8wekyb3d8bbwE!App"));       // publisher is lower base32
        CHECK(!packaged_aumid_valid("Microsoft.Windows Calculator_8wekyb3d8bbwe!App"));
        CHECK(!packaged_aumid_valid("a\\b_8wekyb3d8bbwe!App") && !packaged_aumid_valid("x_8wekyb3d8bbwe!A!B"));
        CHECK(!packaged_aumid_valid("_8wekyb3d8bbwe!App") && !packaged_aumid_valid(".x_8wekyb3d8bbwe!App"));
        CHECK(!packaged_aumid_valid("x_8wekyb3d8bbwe!App/../y") && package_family_of("nope").empty());
        CHECK(app_id_for("C:\\A.lnk") == app_id_for("c:\\a.lnk") && app_id_for("x") != app_id_for("y") && app_id_for("x").size() == 16);
    }
    // L allowlist.
    {
        Decision d = check_launch(L("app", s.apps[0].id), s, root, drives);
        CHECK(d.allowed && d.kind == Kind::App && d.resolved == s.apps[0].launch);
        CHECK(!check_launch(L("app", "C:\\Windows\\System32\\cmd.exe"), s, root, drives).allowed);
        CHECK(!check_launch(L("app", "0000000000000000"), s, root, drives).allowed);
        d = check_launch(L("window", "w4660"), s, root, drives);
        CHECK(d.allowed && d.hwnd == 0x1234);
        CHECK(!check_launch(L("window", "w1"), s, root, drives).allowed);
        d = check_launch(L("url", "https://example.com/x"), s, root, drives);
        CHECK(d.allowed && d.resolved == "https://example.com/x");
        CHECK(!check_launch(L("url", "file:///C:/Windows/System32/calc.exe"), s, root, drives).allowed);
        CHECK(!check_launch(L("url", "ms-settings:privacy"), s, root, drives).allowed);
        CHECK(!check_launch(L("url", "search-ms:query=x"), s, root, drives).allowed);
        d = check_launch(L("file", "/Users/wsm/Windows/C/Users/me/Documents/report.docx"), s, root, drives);
        CHECK(d.allowed && d.kind == Kind::File && d.resolved == "C:\\Users\\me\\Documents\\report.docx");
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/C/Users/me/Downloads/setup.exe"), s, root, drives).allowed);
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/C/Users/me/Desktop/Thing.lnk"), s, root, drives).allowed);
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/C/Users/me/x.exe."), s, root, drives).allowed);
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/E/data.txt"), s, root, drives).allowed);   // drive not shared
        CHECK(!check_launch(L("file", "/Users/wsm/Documents/a.txt"), s, root, drives).allowed);       // Mac-only path
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/C"), s, root, drives).allowed);             // a drive is not a file
        d = check_launch(L("folder", "/Users/wsm/Windows/D/Projects"), s, root, drives);
        CHECK(d.allowed && d.kind == Kind::Folder && d.resolved == "D:\\Projects");
        CHECK(!check_launch(L("cmd", "calc"), s, root, drives).allowed);
        CHECK(!check_launch(L("file", "/Users/wsm/Windows/C/a\nb.txt"), s, root, drives).allowed);
        CHECK(!check_launch("!!", s, root, drives).allowed);
        CHECK(!check_launch(nt::b64_encode_str("{\"v\":2,\"kind\":\"url\",\"target\":\"https://a.b\"}"), s, root, drives).allowed);
    }
    // Rate limit.
    {
        LaunchGate g;
        int ok = 0;
        for (int i = 0; i < 25; ++i) ok += g.allow(1000 + i);
        CHECK(ok == kLaunchBurst);
        CHECK(g.allow(1000 + 60001));
    }
    // Hub + endpoints.
    {
        Hub h;
        h.shared_drives = {"C"};
        std::string l1 = h.update(stub_snapshot());
        CHECK(!l1.empty() && h.update(stub_snapshot()).empty());          // unchanged: nothing to send
        CHECK(h.update(stub_snapshot(), true) == l1);
        h.reconnected();
        CHECK(h.update(stub_snapshot()) == l1);
        Snapshot s2 = stub_snapshot(); s2.apps[1].running = true;
        CHECK(!h.update(s2).empty());
        CHECK(h.on_launch(L("app", s2.apps[1].id), 1000).allowed);
        CHECK(!h.on_launch(L("folder", "/Users/wsm/Windows/D/x"), 1001).allowed);   // D not shared here
        for (int i = 0; i < 12; ++i) h.on_launch(L("url", "https://example.com"), 2000 + i);
        Decision rl = h.on_launch(L("url", "https://example.com"), 3000);
        CHECK(!rl.allowed && rl.reason == "rate limited");
        std::string lj = h.log_json();
        mj::Value lv;
        CHECK(mj::parse(lj, lv) && lv.get("log")->a.size() == 15);
        CHECK(lj.find("example.com") == std::string::npos && lj.find("/Users/") == std::string::npos);   // no targets in the log
        std::vector<std::string> sent;
        auto send = [&](const std::string& x) { sent.push_back(x); return true; };
        auto r = handle_api("GET", "/api/companion/snapshot", h, send);
        CHECK(r && r->status == 200 && mj::parse(r->json, lv) && lv.num("v", 0) == 1);
        r = handle_api("POST", "/api/companion/push", h, send);
        CHECK(r && r->status == 200 && sent.size() == 1 && sent[0].rfind("W ", 0) == 0);
        r = handle_api("POST", "/api/companion/push", h, nullptr);
        CHECK(r && r->status == 503);
        r = handle_api("POST", "/api/companion/snapshot", h, send);
        CHECK(r && r->status == 405);
        CHECK(handle_api("GET", "/api/companion/log", h, send)->status == 200);
        CHECK(handle_api("GET", "/api/companion/log", h, send, 777)->json.rfind("{\"now_ms\":777,\"log\":[", 0) == 0);
        CHECK(h.log_json().rfind("{\"log\":[", 0) == 0);
        CHECK(!handle_api("GET", "/api/mac/apps", h, send));
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_companion_tests: ok\n";
    return 0;
}
