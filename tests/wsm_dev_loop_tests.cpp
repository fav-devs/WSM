// `wsm dev` (src/wsm-runtime/include/wsm/dev_loop.hpp): arguments, the sync rules, what a change means, keep/install/build,
// where Metro runs, the loop's next action, the status line and the helper protocol. Pure: runs anywhere.
// The Mac helper's side of the protocol is tested in tests/dev/wsm-dev.test.mjs.
#include "wsm/dev_loop.hpp"
#include <iostream>
#include <set>
using namespace wsm::runtime;
using namespace wsm::runtime::devloop;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static Probe ready_probe() {
    Probe p;
    p.ok = true; p.exists = true; p.package_json = true; p.dir = "/Users/wsm/build/app";
    p.profile = "simulator"; p.sim_udid = "U1"; p.sim_name = "iPhone 16";
    p.fingerprint = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    return p;
}

int main() {
    // ------------------------------------------------------------ arguments
    {
        Options o; std::string e;
        CHECK(parse_args({}, o, e) && o.verb == "run" && o.project.empty() && o.metro == Metro::Auto && o.port == 8081 && o.open && o.rebuild);
        Options a; CHECK(parse_args({"myapp", "--metro", "mac", "--port", "9000", "--no-open", "--no-rebuild", "--build", "--profile", "sim",
                                     "--simulator", "iPhone 16", "--src", "C:\\src\\myapp", "--mac-dir", "~/build/x"}, a, e));
        CHECK(a.project == "myapp" && a.metro == Metro::Mac && a.port == 9000 && !a.open && !a.rebuild && a.build && a.profile == "sim" &&
              a.simulator == "iPhone 16" && a.src == "C:\\src\\myapp" && a.mac_dir == "~/build/x");
        Options b; CHECK(parse_args({"bench", "app", "--runs", "20", "--file", "src/App.tsx"}, b, e) && b.verb == "bench" && b.runs == 20 && b.bench_file == "src/App.tsx");
        Options c; CHECK(!parse_args({"app", "--metro", "linux"}, c, e) && e.find("--metro") != std::string::npos);
        Options d; CHECK(!parse_args({"app", "--port", "80"}, d, e));
        Options f; CHECK(!parse_args({"app", "--wat"}, f, e) && e == "unknown option --wat");
        Options g; CHECK(!parse_args({"app", "other"}, g, e));
        Options h; CHECK(!parse_args({"../x"}, h, e));
        Options i; CHECK(!parse_args({"app", "--file", "x"}, i, e));                 // --file is bench's
        Options j; CHECK(!parse_args({"app", "--no-sync", "--metro", "windows"}, j, e));
        Options k; CHECK(!parse_args({"bench", "app", "--no-sync"}, k, e));
        Options l; CHECK(!parse_args({"bench", "app", "--runs", "1"}, l, e));
        CHECK(valid_project("My.App_2-x") && !valid_project("-x") && !valid_project("a b") && !valid_project(""));
        CHECK(name_from_folder("C:\\src\\my-app\\") == "my-app");
        CHECK(name_from_folder("C:\\src\\My App") == "My-App");
        CHECK(name_from_folder("C:\\src\\.hidden") == "hidden");
        CHECK(name_from_folder("C:\\") == "");
    }

    // ------------------------------------------------------------ sync rules
    {
        const auto r = default_rules();
        CHECK(ignored(r, "node_modules/react/index.js"));
        CHECK(ignored(r, "packages/ui/node_modules/x/y.js"));
        CHECK(ignored(r, ".git/HEAD"));
        CHECK(ignored(r, "ios/Pods/Foo.h"));
        CHECK(ignored(r, "ios/build/Build/x.o"));
        CHECK(ignored(r, "android/app/build/outputs/a.apk"));
        CHECK(ignored(r, "dist/index.html"));
        CHECK(ignored(r, "build"));
        CHECK(!ignored(r, "src/build/helpers.ts"));          // "build" only at the top
        CHECK(!ignored(r, "ios/MyApp/AppDelegate.swift"));    // native source is synced (bare projects build from it)
        CHECK(!ignored(r, "android/app/src/main/AndroidManifest.xml"));
        CHECK(ignored(r, "src/.App.tsx.swp"));
        CHECK(ignored(r, "src/App.tsx~"));
        CHECK(ignored(r, "src/App.tsx___jb_tmp___"));
        CHECK(ignored(r, "src/.#App.tsx"));
        CHECK(ignored(r, "docs/~$report.docx"));
        CHECK(ignored(r, "App.js.wsmdev-bench.bak"));
        CHECK(!ignored(r, "src/App.tsx"));
        CHECK(!ignored(r, "app.json"));
        CHECK(!ignored(r, ".env"));
        CHECK(!ignored(r, "node_modules_backup.txt"));        // a segment matches whole names only

        const auto extra = parse_wsmignore("# comment\nassets/videos/\n*.mp4\nsecrets\n../escape\n**/x\n\n  tmp  \r\n");
        CHECK(extra.size() == 4);
        CHECK(extra[0].kind == "path" && extra[0].value == "assets/videos");
        CHECK(extra[1].kind == "suffix" && extra[1].value == ".mp4");
        CHECK(extra[2].kind == "seg" && extra[2].value == "secrets");
        CHECK(extra[3].kind == "seg" && extra[3].value == "tmp");
        CHECK(ignored(extra, "assets/videos/intro.mov"));
        CHECK(ignored(extra, "assets/intro.mp4"));
        CHECK(!ignored(extra, "assets/videos2/a"));

        CHECK(safe_rel("src/App.tsx") && safe_rel("a b/c"));
        for (const char* bad : {"", "/etc", "../x", "a/../b", "a/./b", "a//b", "a\\b", "a\nb"}) CHECK(!safe_rel(bad));
        CHECK(rule_line({"seg", "node_modules"}) == "I seg node_modules\n");
    }

    // ------------------------------------------------------------ what a change means
    {
        CHECK(native_sensitive("package.json") && native_sensitive("app.json") && native_sensitive("app.config.ts") && native_sensitive("eas.json"));
        CHECK(native_sensitive("ios/MyApp/Info.plist") && native_sensitive("android/build.gradle") && native_sensitive("plugins/withFoo.js"));
        CHECK(native_sensitive("yarn.lock") && native_sensitive("patches/react-native+0.80.patch") && native_sensitive("modules/my-module/index.ts"));
        CHECK(!native_sensitive("src/App.tsx") && !native_sensitive("app/(tabs)/index.tsx") && !native_sensitive("assets/icon.png"));
        CHECK(!native_sensitive("src/package.json"));        // only the project's own
        CHECK(deps_sensitive("package-lock.json") && !deps_sensitive("app.json"));
        CHECK(metro_restart("metro.config.js") && metro_restart("babel.config.js") && !metro_restart("src/metro.config.js"));
        const auto k = classify({"src/App.tsx", "src/b.tsx"});
        CHECK(k.files == 2 && !k.native && !k.deps && !k.metro);
        const auto n = classify({"src/App.tsx", "package.json", "babel.config.js"});
        CHECK(n.files == 3 && n.native && n.deps && n.metro);
    }

    // ------------------------------------------------------------ keep, install or build
    {
        Probe p = ready_probe();
        auto plan = plan_install(p, false);
        CHECK(plan.step == InstallStep::Build && plan.why == "no build with this native fingerprint yet");

        p.artifact = "/Users/wsm/Desktop/app-simulator.tar.gz";
        plan = plan_install(p, false);
        CHECK(plan.step == InstallStep::Install && plan.artifact == p.artifact);

        p.installed_on_sim = true; p.installed_udid = "U1"; p.installed_fingerprint = p.fingerprint;
        plan = plan_install(p, false);
        CHECK(plan.step == InstallStep::Ready && !plan.warn);
        CHECK(plan_install(p, true).step == InstallStep::Build);                       // --build
        CHECK(plan_install(p, true, true).step == InstallStep::Ready);                 // ...but not again after the build

        p.installed_udid = "OTHER";                                                     // installed on another simulator
        CHECK(plan_install(p, false).step == InstallStep::Install);

        p.installed_udid = "U1"; p.installed_fingerprint = "bbbbbbbbbbbbbbbbbbbb";       // native code changed
        p.artifact.clear();
        plan = plan_install(p, false);
        CHECK(plan.step == InstallStep::Build && plan.why.find("bbbbbbb -> aaaaaaa") != std::string::npos);
        plan = plan_install(p, false, true);
        CHECK(plan.step == InstallStep::Fail && plan.why.find("recorded no build") != std::string::npos);
        p.artifact = "/x.tar.gz";
        CHECK(plan_install(p, false).step == InstallStep::Install);

        Probe nf = ready_probe(); nf.fingerprint.clear();                               // no @expo/fingerprint
        CHECK(plan_install(nf, false).step == InstallStep::Build);
        nf.installed_on_sim = true; nf.installed_udid = "U1";
        plan = plan_install(nf, false);
        CHECK(plan.step == InstallStep::Ready && plan.warn);
        nf.installed_on_sim = false; nf.artifact = "/y.tar.gz";
        CHECK(plan_install(nf, false).step == InstallStep::Install);

        Probe bad = ready_probe(); bad.profile_error = "eas.json has no build profile with ...";
        CHECK(plan_install(bad, false).step == InstallStep::Fail && plan_install(bad, false).why == bad.profile_error);
        Probe nosim = ready_probe(); nosim.sim_udid.clear(); nosim.sim_error = "no iPhone simulator";
        CHECK(plan_install(nosim, false).why == "no iPhone simulator");
        Probe gone = ready_probe(); gone.exists = false;
        CHECK(plan_install(gone, false).why.find("no project at /Users/wsm/build/app") != std::string::npos);
        CHECK(plan_install(Probe{}, false).step == InstallStep::Fail);

        const Probe q = parse_probe(R"({"ok":true,"dir":"/Users/wsm/build/app","exists":true,"packageJson":true,"easJson":true,"expoCli":true,
            "profile":"simulator","profileError":"","fingerprint":"abc","fingerprintSource":"macbuild","artifact":"/a.tar.gz","macbuild":"/m",
            "registered":"/Users/wsm/build/app","deps":{"present":true,"current":false,"stamp":"x","command":["npm","ci"]},
            "simulator":{"udid":"U1","name":"iPhone 16","state":"Booted"},
            "installed":{"fingerprint":"abc","udid":"U1","bundleId":"com.x.app","schemes":["exp+app"],"profile":"simulator","onSimulator":true}})");
        CHECK(q.ok && q.exists && q.package_json && q.eas_json && q.expo_cli && q.profile == "simulator" && q.fingerprint == "abc");
        CHECK(q.fingerprint_source == "macbuild" && q.artifact == "/a.tar.gz" && q.deps_present && !q.deps_current);
        CHECK(q.sim_udid == "U1" && q.sim_name == "iPhone 16" && q.installed_bundle == "com.x.app" && q.installed_on_sim);
        CHECK(plan_install(q, false).step == InstallStep::Ready);
        CHECK(!parse_probe("not json").ok && !parse_probe("not json").error.empty());
        CHECK(parse_probe(R"({"ok":false,"error":"bad project name: x"})").error == "bad project name: x");
    }

    // ------------------------------------------------------------ where Metro runs
    {
        MetroInput in; in.windows_src = true; in.windows_node = true;
        auto c = choose_metro(in);
        CHECK(c.metro == kDefaultMetro && !c.error && c.why.find("default") != std::string::npos);
        in.bench.ok = true; in.bench.windows_ms = 120; in.bench.mac_ms = 260;
        c = choose_metro(in);
        CHECK(c.metro == Metro::Windows && c.why.find("windows 120 ms, mac 260 ms") != std::string::npos);
        in.bench.windows_ms = 300; in.bench.mac_ms = 140;
        CHECK(choose_metro(in).metro == Metro::Mac);
        in.bench.windows_ms = 150; in.bench.mac_ms = 140;               // within the margin: the default
        c = choose_metro(in);
        CHECK(c.metro == kDefaultMetro && c.why.find("about the same") != std::string::npos);
        in.requested = Metro::Mac;
        CHECK(choose_metro(in).metro == Metro::Mac);
        MetroInput only_mac;                                           // no Windows folder
        CHECK(choose_metro(only_mac).metro == Metro::Mac && choose_metro(only_mac).why == "the project is only in the Mac");
        only_mac.requested = Metro::Windows;
        CHECK(choose_metro(only_mac).error);
        MetroInput no_node; no_node.windows_src = true;
        CHECK(choose_metro(no_node).metro == Metro::Mac);
        no_node.requested = Metro::Windows;
        CHECK(choose_metro(no_node).error && choose_metro(no_node).why.find("Node.js") != std::string::npos);
        CHECK(clearly_faster(100, 130) && !clearly_faster(100, 112) && !clearly_faster(300, 320) && clearly_faster(300, 340));

        CHECK(metro_url(Metro::Windows, 8081) == "http://10.0.2.2:8081" && metro_url(Metro::Mac, 8082) == "http://localhost:8082");
        CHECK(metro_hostname(Metro::Windows) == "10.0.2.2");
        const auto wa = windows_metro_args(true, true, 8081);
        CHECK(wa.size() == 6 && wa[0] == "node_modules\\expo\\bin\\cli" && wa[2] == "--dev-client" && wa[3] == "--localhost" && wa[5] == "8081");
        CHECK(windows_metro_args(false, true, 9000)[0] == "node_modules\\react-native\\cli.js");
        CHECK(windows_metro_args(false, false, 8081).empty());

        std::vector<double> v = {50, 10, 40, 20, 30};
        CHECK(median(v) == 30 && percentile(v, 0) == 10 && percentile(v, 1) == 50 && percentile({}, 0.5) == 0);
        CHECK(percentile({10, 20}, 0.9) > 18.9 && percentile({10, 20}, 0.9) < 19.1);
        Bench b; b.project = "app"; b.when_ms = 1700000000000; b.windows_ms = 123.4; b.windows_p90 = 150; b.windows_n = 10; b.mac_ms = 7.25; b.mac_p90 = 9; b.mac_n = 10;
        const Bench r = parse_bench(bench_json(b));
        CHECK(r.ok && r.project == "app" && r.when_ms == 1700000000000 && r.windows_ms == 123 && r.mac_ms > 7.1 && r.mac_ms < 7.4 && r.windows_n == 10);
        CHECK(!parse_bench("{}").ok && !parse_bench(R"({"windows":{"median_ms":1,"n":2},"mac":{"median_ms":1,"n":9}})").ok);

        std::set<std::string> files = {"App.tsx", "src/main.ts", "app/_layout.tsx"};
        auto exists = [&](const std::string& f) { return files.count(f) > 0; };
        CHECK(pick_bench_file("./src/main", exists) == "src/main.ts");
        CHECK(pick_bench_file("expo-router/entry", exists) == "App.tsx");
        CHECK(pick_bench_file("node_modules/expo/AppEntry.js", exists) == "App.tsx");
        files.erase("App.tsx");
        CHECK(pick_bench_file("expo-router/entry", exists) == "app/_layout.tsx");
        CHECK(pick_bench_file("../outside.js", [](const std::string&) { return true; }) == "App.tsx");
        files.clear();
        CHECK(pick_bench_file("", exists).empty());
        CHECK(bench_marker(3) == "\n// wsm dev bench 3\n");
    }

    // ------------------------------------------------------------ the loop's next action
    {
        Health h;
        h.metro_ready = true;
        CHECK(next_action(h) == Action::None);
        Health w = h; w.daemon_up = false; w.mac_ready = false;
        CHECK(next_action(w) == Action::WaitWsm);
        Health m = h; m.mac_ready = false; m.mac_state = "paused"; m.session_alive = false; m.metro_alive = false;
        CHECK(next_action(m) == Action::WaitMac);               // never woken by wsm dev, never restarted against a resting Mac
        Health back = h; back.disconnected = true; back.session_alive = false;
        CHECK(next_action(back) == Action::Reconnect);
        Health s = h; s.session_alive = false; s.metro_alive = false;
        CHECK(next_action(s) == Action::RestartSession);
        Health mt = h; mt.metro_alive = false;
        CHECK(next_action(mt) == Action::RestartMetro);
        Health cfg = h; cfg.metro_dirty = true;
        CHECK(next_action(cfg) == Action::RestartMetro);
        Health nat = h; nat.native_dirty = true;
        CHECK(next_action(nat) == Action::CheckNative);
        nat.building = true;
        CHECK(next_action(nat) == Action::None);
        Health app = h; app.app_down = true; app.app_reopen_wait = true;
        CHECK(next_action(app) == Action::None);                // ended again soon after a reopen: the backoff first
        app.app_reopen_wait = false;
        CHECK(next_action(app) == Action::OpenApp);
        app.open_app = false;
        CHECK(next_action(app) == Action::None);
        app.open_app = true; app.metro_ready = false;
        CHECK(next_action(app) == Action::None);                // nothing to load from yet
        app.metro_ready = true; app.building = true;
        CHECK(next_action(app) == Action::None);                // the build installs and opens it
        CHECK(std::string(action_name(Action::CheckNative)) == "check-native");

        CHECK(backoff_ms(0) == 0 && backoff_ms(1) == 1000 && backoff_ms(2) == 2000 && backoff_ms(5) == 16000 && backoff_ms(6) == 30000 && backoff_ms(60) == 30000);

        CHECK(on_fingerprint("a", "a", true) == NativeStep::Nothing);
        CHECK(on_fingerprint("a", "", true) == NativeStep::Nothing);     // couldn't compute: no rebuild on a guess
        CHECK(on_fingerprint("a", "b", true) == NativeStep::Rebuild);
        CHECK(on_fingerprint("a", "b", false) == NativeStep::WarnOnly);
        CHECK(on_fingerprint("", "b", true) == NativeStep::Rebuild);
    }

    // ------------------------------------------------------------ the status line
    {
        StatusView v;
        v.project = "app"; v.metro = Metro::Windows; v.port = 8081; v.metro_state = "ready"; v.app_state = "running"; v.sim_name = "iPhone 16";
        v.mac_state = "ready"; v.native = "a1b2c3d"; v.synced_files = 12; v.last_sync_ms = 8.4;
        CHECK(status_line(v) == "app  metro windows:8081 ready  app running (iPhone 16)  native a1b2c3d  synced 12 (8.4 ms)");
        v.mac_state = "resting"; v.app_state.clear(); v.sim_name.clear(); v.synced_files = 0;
        CHECK(status_line(v) == "app  metro windows:8081 ready  app ?  mac resting  native a1b2c3d");
        const std::string cut = status_line(v, 30);
        CHECK(cut.size() == 29 && cut.substr(26) == "...");
        CHECK(fmt_ms(8.44) == "8.4" && fmt_ms(123.6) == "124");
    }

    // ------------------------------------------------------------ the helper protocol
    {
        CHECK(write_header(5, 1700000000123, "src/a b.js") == "W 5 1700000000123 src/a b.js\n");
        CHECK(delete_line("old.js") == "D old.js\n" && sync_line(7) == "S 7\n");
        CHECK(control_line(3, "probe", "") == "C 3 probe {}\n");
        CHECK(control_line(4, "open", R"({"udid":"U1"})") == "C 4 open {\"udid\":\"U1\"}\n");
        CHECK(listing({{"a.js", 10, 1000}, {"dir/b c.js", 20, 2000}}) == "L 2\n10 1000 a.js\n20 2000 dir/b c.js\n");
        CHECK(listing({}) == "L 0\n");

        auto r = parse_reply("S 7 2 18 5\r\n", false);
        CHECK(r.kind == 'S' && r.id == 7 && r.files == 2 && r.bytes == 18 && r.ms == 5);
        r = parse_reply(R"(R 12 {"ok":true,"x":"a b"})", false);
        CHECK(r.kind == 'R' && r.id == 12 && r.text == R"({"ok":true,"x":"a b"})");
        r = parse_reply("O 12 building app for ios", false);
        CHECK(r.kind == 'O' && r.id == 12 && r.text == "building app for ios");
        r = parse_reply("N 3", false);
        CHECK(r.kind == 'N' && r.id == 3);
        r = parse_reply("X 0", false);
        CHECK(r.kind == 'X' && r.id == 0);
        r = parse_reply("E refused ../x", false);
        CHECK(r.kind == 'E' && r.text == "refused ../x");
        r = parse_reply("N 3", true);
        CHECK(r.kind == 'P' && r.text == "N 3");                 // inside a list a line is a path, whatever it looks like
        CHECK(parse_reply("garbage", false).kind == '?');
        CHECK(parse_reply("R", false).kind == '?');

        CHECK(parse_update("U 1797350426445 1") == 1797350426445 && parse_update("READY") == -1 && parse_update("U x") == -1);
        CHECK(metro_bundled_line("iOS Bundled 412ms index.js (1 module)") && !metro_bundled_line("Waiting on http://localhost:8081"));

        const std::string h = helper_command({"session", "--name", "my app"});
        CHECK(h == "[ -x \"$HOME/bin/wsmg\" ] || exit 199; exec \"$HOME/bin/wsmg\" dev session --name 'my app'");
        CHECK(session_args("app", "").size() == 3 && session_args("app", "~/x").back() == "~/x");

        // The pushed app state.
        const Reply a = parse_reply("A running 4321", false);
        CHECK(a.kind == 'A' && a.text == "running 4321");
        CHECK(parse_reply("A stopped", false).kind == 'A');
        AppEvent ev = parse_app("running 4321");
        CHECK(ev.ok && ev.running && ev.pid == 4321);
        ev = parse_app("stopped");
        CHECK(ev.ok && !ev.running);
        CHECK(!parse_app("running").ok && !parse_app("running x").ok && !parse_app("bogus").ok && !parse_app("running 99999999999999").ok);
    }

    // The app watch: reopen at once after a long run, with the backoff after quick ends.
    {
        AppWatch w;
        CHECK(!w.down() && !w.waiting(0));
        w.on(parse_app("running 10"), 1000);
        CHECK(!w.down() && w.pid == 10);
        w.on(parse_app("stopped"), 2000);                       // ended after 1 s
        CHECK(w.down());
        w.reopening(2000);
        CHECK(!w.down() && w.waiting(2500) && !w.waiting(3000)); // 1 s
        w.on(parse_app("running 11"), 3000);
        w.on(parse_app("stopped"), 3500);
        w.reopening(3500);
        CHECK(w.reopens == 2 && w.waiting(5400) && !w.waiting(5500));   // 2 s
        w.on(parse_app("running 12"), 6000);
        w.on(parse_app("stopped"), 6000 + kAppStableMs);         // ran a while: the count starts again
        CHECK(w.reopens == 0 && w.down());
        w.reopening(40000);
        CHECK(w.reopens == 1 && !w.waiting(41000));
        w.on(parse_app("bogus"), 50000);
        CHECK(!w.known);
        w.on(parse_app("stopped"), 50000);                      // "stopped" without a run (it never started)
        w.opened();
        CHECK(!w.down());
    }

    // The helper check (`wsmg dev version`).
    {
        CHECK(check_helper(0, "2\n", "").ok);
        CHECK(check_helper(0, "7\n", "").ok);
        CHECK(!check_helper(0, "1\n", "").ok && check_helper(0, "1\n", "").why.find("older than this wsm.exe") != std::string::npos);
        CHECK(check_helper(0, "", "").why.find("no version") != std::string::npos);
        CHECK(check_helper(199, "", "").why.find("aren't installed in the Mac yet") != std::string::npos);
        const HelperCheck old = check_helper(2, "", "usage: wsmg <command> [args]\n...\nwsmg: unknown command: dev\n");
        CHECK(!old.ok && old.why.find("no `wsmg dev`") != std::string::npos && old.why.find("Update") != std::string::npos);
        const HelperCheck node = check_helper(4, "", "wsmg: wsm dev needs Node.js 22 or newer in the Mac (it has v18.19.0)\n");
        CHECK(!node.ok && node.why == "wsm dev needs Node.js 22 or newer in the Mac (it has v18.19.0)");
        CHECK(check_helper(3, "", "").why == "wsm dev needs Node.js 22 or newer in the Mac");
        CHECK(check_helper(127, "", "wsmg: missing src/wsm-guest/dev/wsm-dev.mjs in /x\n").why.find("Reinstall") != std::string::npos);
        CHECK(check_helper(255, "", "ssh: connect to host 127.0.0.1 port 10022: Connection refused\n").why.find("can't reach the Mac") == 0);
        CHECK(check_helper(9, "", "boom\n").why == "the Mac helper failed (exit 9): boom");
    }

    // wsmd's event stream.
    {
        SseReader r;
        CHECK(r.push("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n").empty() && r.status() == 0);
        auto ev = r.push("\r\nretry: 2000\n\nevent: state\ndata: {\"vm\":{\"state\":\"ready\",\"guest_connected\":true}}\n\nevent: pi");
        CHECK(r.status() == 200 && ev.size() == 1 && ev[0].event == "state");
        CHECK(macshell::ready(vm_of_state(ev[0].data)));
        ev = r.push("ng\r\ndata: {\"status_age_ms\":420}\r\n\r\n: a comment\n\ndata: a\ndata: b\n\n");
        CHECK(ev.size() == 2 && ev[0].event == "ping" && ev[0].data == "{\"status_age_ms\":420}" && ev[1].event == "message" && ev[1].data == "a\nb");
        SseReader old;
        old.push("HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\n{}");
        CHECK(old.status() == 404);
        SseReader junk;
        junk.push("SSH-2.0-OpenSSH\r\n\r\n");
        CHECK(junk.status() == -1);

        const auto paused = vm_of_state("{\"vm\":{\"state\":\"paused\",\"guest_connected\":false},\"setup\":null,\"windows\":[]}");
        CHECK(paused.ok && !macshell::ready(paused) && mac_state_name(true, paused) == "resting");
        CHECK(!vm_of_state("{\"vm\":null}").ok && !vm_of_state("nope").ok);
        CHECK(mac_state_name(false, paused) == "unknown");
        macshell::VmStatus st; st.state = "stopped";
        CHECK(mac_state_name(true, st) == "shut down");
        st.state = "ready"; st.guest_connected = false;
        CHECK(mac_state_name(true, st) == "connecting");        // macOS up, WSM's helper in it not yet
        st.guest_connected = true;
        CHECK(mac_state_name(true, st) == "ready");
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_dev_loop_tests: ok\n";
    return 0;
}
