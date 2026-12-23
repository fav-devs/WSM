#pragma once
// extra_args_merge.hpp - vm.toml's extra_args belongs to WSM only in part. reims-ctl's `set --extra-args` REPLACES the
// whole list, so before this existed every regeneration dropped what the user (or an installer such as
// packaging/qemu/virtio-fs-wsm/real-mac/install-real-mac.ps1, which adds `-device wsm-fs-pci,...,addr=0xb`) had added.
// Now: the arguments WSM generates are recognised by what they are (is_owned) and replaced; every other argument is kept,
// in its original order, after WSM's. Regenerating twice gives the same list. Pure C++20, tested on Linux
// (tests/bus/wsm_device_settings_tests.cpp).
#include <string>
#include <vector>

#include "qemu_extra_args.hpp"

namespace wsm::runtime::xargs {

// Splits an --extra-args string the way reims-ctl reads it: spaces separate, '...' quotes (a quote inside is '\'').
inline std::vector<std::string> split_args(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool in_tok = false, q = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (q) {
            if (c == '\'') q = false; else cur += c;
        } else if (c == '\'') {
            q = in_tok = true;
        } else if (c == '\\' && i + 1 < s.size() && s[i + 1] == '\'') {   // the '\'' idiom's middle part, outside quotes
            cur += '\''; ++i; in_tok = true;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (in_tok) { out.push_back(cur); cur.clear(); in_tok = false; }
        } else {
            cur += c; in_tok = true;
        }
    }
    if (in_tok) out.push_back(cur);
    return out;
}

// The extra_args of a vm.toml: a TOML array of strings (what reims-ctl writes), or one string split like split_args.
// No extra_args key: empty.
inline std::vector<std::string> parse_toml_extra_args(const std::string& toml) {
    std::size_t at = std::string::npos;
    for (std::size_t p = 0; p < toml.size();) {
        std::size_t e = toml.find('\n', p);
        if (e == std::string::npos) e = toml.size();
        std::size_t i = p;
        while (i < e && (toml[i] == ' ' || toml[i] == '\t')) ++i;
        if (toml.compare(i, 10, "extra_args") == 0) {
            std::size_t j = i + 10;
            while (j < e && (toml[j] == ' ' || toml[j] == '\t')) ++j;
            if (j < e && toml[j] == '=') { at = j + 1; break; }
        }
        p = e + 1;
    }
    std::vector<std::string> out;
    if (at == std::string::npos) return out;
    auto skip_ws = [&](std::size_t& i) { while (i < toml.size() && (toml[i] == ' ' || toml[i] == '\t' || toml[i] == '\r' || toml[i] == '\n')) ++i; };
    skip_ws(at);
    if (at >= toml.size()) return out;
    auto read_str = [&](std::size_t& i, std::string& s) {   // at the opening quote
        const char q = toml[i++];
        s.clear();
        while (i < toml.size() && toml[i] != q) {
            if (q == '"' && toml[i] == '\\' && i + 1 < toml.size()) {
                const char n = toml[i + 1];
                s += n == 'n' ? '\n' : n == 't' ? '\t' : n == 'r' ? '\r' : n;
                i += 2;
            } else {
                s += toml[i++];
            }
        }
        if (i < toml.size()) ++i;
    };
    if (toml[at] == '"' || toml[at] == '\'') {
        std::string s;
        read_str(at, s);
        return split_args(s);
    }
    if (toml[at] != '[') return out;
    ++at;
    while (at < toml.size()) {
        skip_ws(at);
        if (at >= toml.size() || toml[at] == ']') break;
        if (toml[at] == '#') { while (at < toml.size() && toml[at] != '\n') ++at; continue; }
        if (toml[at] == ',') { ++at; continue; }
        if (toml[at] == '"' || toml[at] == '\'') { std::string s; read_str(at, s); out.push_back(s); }
        else ++at;   // not a string: skip
    }
    return out;
}

inline bool starts_with(const std::string& s, const char* p) { return s.compare(0, std::char_traits<char>::length(p), p) == 0; }
inline bool has(const std::string& s, const char* p) { return s.find(p) != std::string::npos; }

// Is `flag value` one WSM generates (and so regenerates)? Everything else is the user's or an installer's and is kept.
// Deliberately NOT owned: -device wsm-fs-pci (native shared folder), any other -device/-drive/-qmp/-netdev.
inline bool is_owned(const std::string& flag, const std::string& value) {
    if (flag == "-vnc") return has(value, "display=gfx") &&   // WSM's own always name the vGPU; a user's on the same port doesn't
        (starts_with(value, "127.0.0.1:15,") || starts_with(value, "127.0.0.1:16,") || starts_with(value, "127.0.0.1:17,") || starts_with(value, "127.0.0.1:18,"));
    if (flag == "-set") return starts_with(value, "drive.disk.detect-zeroes") || starts_with(value, "drive.disk.l2-cache-size");
    if (flag == "-qmp") return has(value, "wsm-in.sock") || has(value, "wsm-cap.sock") || has(value, "wsm-ctl.sock");
    if (flag == "-global") return starts_with(value, "reims-graphics-pci.resolution=") || starts_with(value, "reims-graphics-pci.displays=");
    if (flag == "-audiodev") return has(value, "id=snd1");
    if (flag == "-netdev") return has(value, "id=lan0");
    if (flag == "-drive") return has(value, "id=wsmpayload") || has(value, "id=wsmwork");   // wsmwork: the macOS 27 build's work disk
    if (flag == "-device")
        return starts_with(value, "wsm-bus-pci") || starts_with(value, "wsm-uvc") || starts_with(value, "wsm-bt,") || has(value, "id=lan0") || has(value, "id=audio1") ||
               has(value, "drive=wsmpayload") || has(value, "drive=wsmwork");
    return false;
}

inline bool is_flag(const std::string& t) { return t.size() > 1 && t[0] == '-'; }

// One argument as reims-ctl's --extra-args wants it: bare when plain, else single-quoted.
inline std::string render_token(const std::string& t) {
    bool plain = !t.empty();
    for (char c : t)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string("_.,:=/+@%-").find(c) != std::string::npos))
            plain = false;
    return plain ? t : qemu_extra_arg(t);
}

// The user's / installers' arguments in `existing` (vm.toml's list): everything that is not WSM's, in order, whole
// `flag value` groups. Arguments that cannot be passed back through the command line (a double quote or a line
// break) are reported in `unsafe` instead of being lost silently.
inline std::vector<std::string> preserved_args(const std::vector<std::string>& existing, std::vector<std::string>* unsafe = nullptr) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < existing.size();) {
        std::vector<std::string> group{existing[i]};
        if (is_flag(existing[i]) && i + 1 < existing.size() && !is_flag(existing[i + 1])) group.push_back(existing[i + 1]);
        i += group.size();
        if (group.size() == 2 && is_owned(group[0], group[1])) continue;
        bool bad = false;
        for (const auto& t : group) if (t.find_first_of("\"\r\n") != std::string::npos) bad = true;
        if (bad) { if (unsafe) unsafe->push_back(group[0] + (group.size() > 1 ? " " + group[1] : "")); continue; }
        out.insert(out.end(), group.begin(), group.end());
    }
    return out;
}

// The complete --extra-args string: WSM's arguments (`wsm_args`, as generated) then the preserved ones.
inline std::string merge(const std::string& wsm_args, const std::vector<std::string>& existing, std::vector<std::string>* unsafe = nullptr) {
    std::string o = wsm_args;
    for (const auto& t : preserved_args(existing, unsafe)) o += (o.empty() ? "" : " ") + render_token(t);
    return o;
}

// The token list that merge() produces, to compare with what vm.toml holds (skip the rewrite when equal).
inline std::vector<std::string> merged_tokens(const std::string& wsm_args, const std::vector<std::string>& existing) {
    std::vector<std::string> t = split_args(wsm_args);
    for (const auto& p : preserved_args(existing)) t.push_back(p);
    return t;
}

} // namespace wsm::runtime::xargs
