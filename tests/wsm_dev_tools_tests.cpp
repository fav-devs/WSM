#include "wsm/dev_tools.hpp"
#include <iostream>
using namespace wsm::runtime::devtools;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static const char* kFull =
    "##XCSEL\n/Applications/Xcode.app/Contents/Developer\n"
    "##XCV\nXcode 15.4\nBuild version 15F31d\n"
    "##CLT\npackage-id: com.apple.pkg.CLTools_Executables\nversion: 15.3.0.0.1.1708646388\nvolume: /\nlocation: /\n"
    "##SIMS\n== Devices ==\n-- iOS 17.5 --\n    iPhone 15 (4A1B2C3D-0000-0000-0000-000000000001) (Shutdown)\n"
    "    iPhone 15 Pro Max (4A1B2C3D-0000-0000-0000-000000000002) (Booted)\n-- watchOS 10.5 --\n    Apple Watch Series 9 (45mm) (4A1B2C3D-0000-0000-0000-000000000003) (Shutdown)\n"
    "##IDS\n  1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: Jane Doe (AB12CD34EF)\"\n"
    "  2) FEDCBA9876543210FEDCBA9876543210FEDCBA98 \"Developer ID Application: Acme \"Co\" (ZZ99)\"\n     2 valid identities found\n"
    "##END\n";

int main() {
    auto r = parse_report(kFull);
    CHECK(r.xcode.installed && r.xcode.version == "15.4" && r.xcode.build == "15F31d" && r.xcode.path == "/Applications/Xcode.app/Contents/Developer");
    CHECK(r.clt.installed && r.clt.version == "15.3.0.0.1.1708646388");
    CHECK(r.simulators.size() == 3);
    CHECK(r.simulators[0].name == "iPhone 15" && r.simulators[0].runtime == "iOS 17.5" && r.simulators[0].state == "Shutdown");
    CHECK(r.simulators[1].name == "iPhone 15 Pro Max" && r.simulators[1].state == "Booted");
    CHECK(r.simulators[2].name == "Apple Watch Series 9 (45mm)" && r.simulators[2].runtime == "watchOS 10.5");
    CHECK(r.identities.size() == 2 && r.identities[0].hash == "0123456789ABCDEF0123456789ABCDEF01234567" && r.identities[0].name == "Apple Development: Jane Doe (AB12CD34EF)");
    // Command Line Tools only
    auto c = parse_report("##XCSEL\n/Library/Developer/CommandLineTools\n##XCV\nxcode-select: error: tool 'xcodebuild' requires Xcode, but active developer directory '/Library/Developer/CommandLineTools' is a command line tools instance\n"
                          "##CLT\nversion: 15.3.0.0.1.1708646388\n##SIMS\nxcrun: error: unable to find utility \"simctl\", not a developer tool or in PATH\n##IDS\n     0 valid identities found\n##END\n");
    CHECK(!c.xcode.installed && c.xcode.path.empty() && c.xcode_select_ok && c.clt.installed && c.simulators.empty() && c.identities.empty());
    // nothing installed
    auto n = parse_report("##XCSEL\nxcode-select: error: unable to get active developer directory\n##XCV\nxcode-select: error: no developer tools were found\n##CLT\nNo receipt for 'com.apple.pkg.CLTools_Executables' found at '/'.\n##SIMS\n##IDS\n     0 valid identities found\n##END\n");
    CHECK(!n.xcode.installed && !n.clt.installed && !n.xcode_select_ok);
    CHECK(parse_report("").simulators.empty() && !parse_report("garbage").xcode.installed);
    // JSON: escaped, and no key material anywhere
    const std::string j = report_json(r);
    CHECK(j.find("\"version\":\"15.4\"") != std::string::npos && j.find("\"state\":\"Booted\"") != std::string::npos);
    CHECK(j.find("Acme \\\"Co\\\"") != std::string::npos);
    CHECK(j.find("PRIVATE") == std::string::npos && std::string(guest_script()).find("export") == std::string::npos && std::string(guest_script()).find("-p codesigning") != std::string::npos);
    CHECK(std::string(guest_script()).find("sudo") == std::string::npos && std::string(guest_script()).find("install") == std::string::npos);   // read-only
    CHECK(terminal_ssh_args(true, "k", 2222) == "ssh wsm");
    CHECK(terminal_ssh_args(false, "C:/k/id", 2230) == "ssh -i \"C:/k/id\" -p 2230 -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR wsm@127.0.0.1");
    CHECK(config_has_wsm_alias("Host a\n  User x\nHost wsm\n  Port 2222\n") && config_has_wsm_alias("Host foo wsm bar\n") && !config_has_wsm_alias("Host wsmdev\nHost other\n") && !config_has_wsm_alias("# Host wsm\n"));
    if (!failures) std::cout << "wsm_dev_tools_tests: all passed\n";
    return failures ? 1 : 0;
}
