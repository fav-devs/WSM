#include "wsm/audio_input.hpp"
#include <iostream>
using namespace wsm::runtime::audio;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    const std::string a = mic_extra_args();
    CHECK(a.find("-audiodev dsound,id=snd1") != std::string::npos);
    CHECK(a.find("streams=2,input-streams=1") != std::string::npos);
    CHECK(a.find("addr=0x8") != std::string::npos);                       // not 0x7 (the output card) and not 0x9 (the LAN card)
    CHECK(a.find("id=snd0") == std::string::npos && a.find("addr=0x7") == std::string::npos);
    CHECK(a.find('"') == std::string::npos && a.find('\'') == std::string::npos);   // goes into reims-ctl's quoted --extra-args string
    CHECK(has_mic_card("... -device virtio-sound-pci,id=audio1,audiodev=snd1 ...") && !has_mic_card("-device virtio-sound-pci,id=audio,audiodev=snd0"));
    CHECK(parse_consent("Allow") == Consent::Allowed && parse_consent("Deny") == Consent::Denied && parse_consent("") == Consent::Unknown);
    CHECK(combine(Consent::Allowed, Consent::Unknown) == Consent::Allowed);
    CHECK(combine(Consent::Allowed, Consent::Denied) == Consent::Denied);
    CHECK(combine(Consent::Denied, Consent::Allowed) == Consent::Denied);
    CHECK(combine(Consent::Unknown, Consent::Allowed) == Consent::Unknown);
    CHECK(std::string(consent_name(Consent::Denied)) == "denied");
    CHECK(nonpackaged_key("C:\\Users\\me\\qemu\\qemu-system-x86_64.exe") == "C:#Users#me#qemu#qemu-system-x86_64.exe");
    if (!failures) std::cout << "wsm_audio_input_tests: all passed\n";
    return failures ? 1 : 0;
}
