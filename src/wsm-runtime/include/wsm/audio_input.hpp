#pragma once
// Microphone for macOS (docs/audio.md). Off by default. The QEMU arguments are pure strings (tested); the consent lookup reads
// the registry value Windows keeps for "Let desktop apps access your microphone".
#include <string>

namespace wsm::runtime::audio {

// The base runtime already has `-audiodev dsound,id=snd0 -device virtio-sound-pci,...,addr=0x7,streams=1`. QEMU 11.1 reports
// input-streams = 0 for streams=1, i.e. an output-only card (measured, docs/audio.md). A microphone needs a card with one more
// stream, so the setting adds a SECOND card, duplex (1 output + 1 input), on its own audiodev and PCI slot (0x8; the LAN card
// uses 0x9). macOS then lists two sound devices and the user picks this one as input. The existing output is not touched.
inline std::string mic_extra_args() {
    return "-audiodev dsound,id=snd1 -device virtio-sound-pci,id=audio1,audiodev=snd1,addr=0x8,streams=2,input-streams=1";
}
inline bool has_mic_card(const std::string& vm_toml_text) { return vm_toml_text.find("id=audio1") != std::string::npos; }

enum class Consent { Allowed, Denied, Unknown };
// The registry value "Value" under ...\CapabilityAccessManager\ConsentStore\microphone: "Allow" or "Deny".
inline Consent parse_consent(const std::string& v) {
    if (v == "Allow") return Consent::Allowed;
    if (v == "Deny") return Consent::Denied;
    return Consent::Unknown;
}
// Effective answer: the global switch AND (when present) the per-program entry for desktop apps. Denied wins; Unknown only when neither is known.
inline Consent combine(Consent global, Consent per_program) {
    if (global == Consent::Denied || per_program == Consent::Denied) return Consent::Denied;
    if (global == Consent::Allowed && per_program != Consent::Denied) return Consent::Allowed;
    return Consent::Unknown;
}
inline const char* consent_name(Consent c) { return c == Consent::Allowed ? "allowed" : c == Consent::Denied ? "denied" : "unknown"; }

// Key name Windows uses under ConsentStore\microphone\NonPackaged for a program: its path with every backslash turned into '#'.
inline std::string nonpackaged_key(std::string exe_path) {
    for (char& c : exe_path) if (c == '\\' || c == '/') c = '#';
    return exe_path;
}

} // namespace wsm::runtime::audio
