// Which QMP socket wsmd uses (qmp_locate.hpp). The real Mac's PC: reims-ctl's socket is %TEMP%\reims-ctl\<hash>.qmp,
// not <vm dir>\qmp.sock, so wsmd's QMP failed, macOS stayed "starting" and the WSM bus was never watched.
#include "wsm/qmp_locate.hpp"

#include <iostream>
#include <set>

using namespace wsm::runtime::qmploc;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main(int, char**) {
    const std::string vm = "C:\\Users\\u\\AppData\\Local\\Programs\\WSM\\runtime\\reims-ctl\\vms\\wsm-default";
    std::set<std::string> files;
    auto exists = [&](const std::string& p) { return files.count(p) > 0; };

    // the argument WSM adds, and recognising it again in vm.toml
    const std::string arg = own_qmp_arg(vm);
    CHECK(arg == "-qmp 'unix:C:/Users/u/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-default/wsm-ctl.sock,server=on,wait=off'");
    CHECK(has_own_qmp("extra_args = [\"-qmp\", \"unix:C:/Users/u/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-default/wsm-ctl.sock,server=on,wait=off\"]", vm));
    CHECK(!has_own_qmp("extra_args = [\"-qmp\", \"unix:C:/x/wsm-in.sock,server=on,wait=off\"]", vm));
    // a comma in the path is doubled for QEMU
    CHECK(own_qmp_arg("C:\\a,b") == "-qmp 'unix:C:/a,,b/wsm-ctl.sock,server=on,wait=off'");

    // -qmp paths in vm.toml (TOML array form) and in a command line; ",," unescaped
    const std::string toml =
        "extra_args = [\"-vnc\", \"127.0.0.1:15,display=gfx\", \"-qmp\", \"unix:C:/v/wsm-in.sock,server=on,wait=off\", "
        "\"-qmp\", \"unix:C:/v/wsm-cap.sock,server=on,wait=off\", \"-qmp\", \"unix:C:/Users/itztr/vms/wsm-default/qmp.sock,server=on,wait=off\", "
        "\"-device\", \"wsm-bus-pci,name=wsm-default,balloon=trim-reset\"]\n";
    auto ps = qmp_paths(toml);
    CHECK(ps.size() == 3);
    CHECK(ps.size() == 3 && ps[2] == "C:/Users/itztr/vms/wsm-default/qmp.sock");
    CHECK(qmp_paths("-qmp unix:C:/a,,b/s.sock,server=on -qmp tcp:127.0.0.1:4444").size() == 1);
    CHECK(qmp_paths("-qmp unix:C:/a,,b/s.sock,server=on")[0] == "C:/a,b/s.sock");
    CHECK(qmp_paths("-name x").empty());

    // 1. nothing known yet: the expected own socket
    Choice c = choose(vm, "", exists, {});
    CHECK(c.from == "expected" && c.path == vm + "\\wsm-ctl.sock");
    // 2. the reims-ctl on the real Mac's PC: only its %TEMP% socket exists (the bug): found
    std::vector<TempSocket> temp = {{"C:\\Users\\u\\AppData\\Local\\Temp\\reims-ctl\\a1b2.qmp", 10},
                                    {"C:\\Users\\u\\AppData\\Local\\Temp\\reims-ctl\\c3d4.qmp", 20}};
    c = choose(vm, "", exists, temp);
    CHECK(c.from == "reims-ctl temp" && c.path == "C:\\Users\\u\\AppData\\Local\\Temp\\reims-ctl\\c3d4.qmp");   // the newest
    // 3. an older reims-ctl: <vm dir>\qmp.sock wins over %TEMP%
    files.insert(vm + "\\qmp.sock");
    c = choose(vm, "", exists, temp);
    CHECK(c.from == "vm dir" && c.path == vm + "\\qmp.sock");
    files.clear();
    // 4. the hand-made workaround (-qmp ...\qmp.sock in vm.toml): used; wsm-in / wsm-cap are never picked (one client each,
    //    held by input and capture)
    files = {"C:\\v\\wsm-in.sock", "C:\\v\\wsm-cap.sock", "C:\\Users\\itztr\\vms\\wsm-default\\qmp.sock"};
    c = choose(vm, toml, exists, temp);
    CHECK(c.from == "vm.toml" && c.path == "C:\\Users\\itztr\\vms\\wsm-default\\qmp.sock");
    files = {"C:\\v\\wsm-in.sock", "C:\\v\\wsm-cap.sock"};
    c = choose(vm, toml, exists, temp);
    CHECK(c.from == "reims-ctl temp");
    // 5. WSM's own socket, once a start has added it, wins over everything
    const std::string with_own = toml + "# " + arg + "\n";
    files.insert(vm + "\\wsm-ctl.sock");
    files.insert(vm + "\\qmp.sock");
    c = choose(vm, with_own, exists, temp);
    CHECK(c.from == "own" && c.path == vm + "\\wsm-ctl.sock");
    // ... but not before QEMU created it (still starting): the others meanwhile
    files.erase(vm + "\\wsm-ctl.sock");
    c = choose(vm, with_own, exists, temp);
    CHECK(c.from == "vm dir");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "wsm_qmp_locate_tests: all passed\n";
    return failures ? 1 : 0;
}
