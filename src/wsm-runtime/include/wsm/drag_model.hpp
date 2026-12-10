// Dragging files out of a Mac app onto Windows (docs/drag-out.md), host side, the pure part (no Win32;
// unit-tested on Linux in tests/wsm_drag_tests.cpp).
//
// The guest's `wsm_apps watch` sees a drag start and sends "D <b64(json)>" with the dragged files. When the
// pointer leaves the Mac window with the button still held, the host takes the drag over: the Mac's drag
// is cancelled (Esc) and a Windows drag (CF_HDROP) starts. Files on a shared Windows drive
// (~/Windows/<letter>/...) are dropped as their Windows paths. Other files are staged in the guest (hard
// link, else copy) and copied over scp. The drop waits until they are there.
#pragma once
#include <cctype>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "wsm/companion_model.hpp"   // guest_to_windows_path, windows_name_ok
#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"      // base64

namespace wsm::runtime::macdrag {

constexpr size_t kMaxFiles = 64;
constexpr size_t kMaxPath = 1024;
constexpr size_t kMaxJson = 96 * 1024;
constexpr int64_t kOfferMaxAgeMs = 30000;
constexpr uint64_t kMaxCopyBytes = 1024ull * 1024 * 1024;   // 1 GiB copied per drag; bigger drags take shared-drive files only

struct File {
    std::string path;   // absolute guest path (NFC)
    uint64_t bytes = 0;
    bool dir = false;
};
struct Offer {
    std::string id;
    std::vector<File> files;
    int64_t at_ms = 0;   // host clock when it arrived
};

inline bool id_valid(const std::string& id) {
    if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
    for (unsigned char c : id)
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

inline bool path_ok(const std::string& p) {
    if (p.size() < 2 || p.size() > kMaxPath || p[0] != '/') return false;
    for (unsigned char c : p)
        if (c < 0x20 || c == 0x7f) return false;
    // No "." or ".." component: the path is used as is in a shell command (quoted) and for mapping.
    size_t i = 1;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        const std::string c = p.substr(i, j - i);
        if (c == "." || c == "..") return false;
        i = j + 1;
    }
    return true;
}

// The D payload. Invalid files are dropped; nullopt when nothing usable is left.
inline std::optional<Offer> parse_offer(const std::string& b64, int64_t now_ms) {
    std::string json;
    if (b64.size() > kMaxJson * 2 || !nt::b64_decode_strict(b64, json) || json.size() > kMaxJson) return std::nullopt;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.num("v", 0) != 1) return std::nullopt;
    Offer o;
    o.id = v.str("id");
    o.at_ms = now_ms;
    const mj::Value* files = v.get("files");
    if (!id_valid(o.id) || !files || !files->is_arr()) return std::nullopt;
    for (auto& f : files->a) {
        if (o.files.size() >= kMaxFiles) break;
        if (!f.is_obj()) continue;
        File x;
        x.path = f.str("path");
        const double b = f.num("bytes", 0);
        x.bytes = b > 0 && b < 1e18 ? static_cast<uint64_t>(b) : 0;
        x.dir = f.boolean("dir", false);
        while (x.path.size() > 1 && x.path.back() == '/') x.path.pop_back();
        if (path_ok(x.path)) o.files.push_back(std::move(x));
    }
    if (o.files.empty()) return std::nullopt;
    return o;
}

// When a drag may become a Windows drag: the offer must have come during this press (it is made when the
// drag starts, so after the button went down) and not be stale; once per press.
class Gate {
public:
    void on_offer(Offer o) { offer_ = std::move(o); }
    void on_press(int64_t now_ms) { pressed_ = true; started_ = false; press_ms_ = now_ms; }
    void on_release() { pressed_ = false; }
    bool pressed() const { return pressed_; }
    // The pointer is outside every Mac window with the button held: the offer to take over, once.
    std::optional<Offer> on_leave(int64_t now_ms) {
        if (!pressed_ || started_ || !offer_) return std::nullopt;
        if (offer_->at_ms < press_ms_ || now_ms - offer_->at_ms > kOfferMaxAgeMs) return std::nullopt;
        started_ = true;
        std::optional<Offer> o = std::move(offer_);
        offer_.reset();
        return o;
    }
private:
    std::optional<Offer> offer_;
    bool pressed_ = false, started_ = false;
    int64_t press_ms_ = 0;
};

// The last path component as a Windows file name: invalid characters become '_', trailing dots and
// spaces go, device names (CON, COM1 ...) get a '_' in front. Never empty.
inline std::string windows_safe_name(const std::string& guest_path) {
    std::string n = guest_path.substr(guest_path.find_last_of('/') + 1);
    for (auto& ch : n) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f || std::string("<>:\"/\\|?*").find(ch) != std::string::npos) ch = '_';
    }
    while (!n.empty() && (n.back() == '.' || n.back() == ' ')) n.pop_back();
    while (!n.empty() && n.front() == ' ') n.erase(0, 1);
    if (n.empty()) n = "file";
    if (!companion::windows_name_ok(n)) n = "_" + n;
    if (n.size() > 200) {                                     // keep the extension
        const size_t dot = n.rfind('.');
        const std::string ext = dot != std::string::npos && n.size() - dot <= 16 ? n.substr(dot) : std::string();
        n = n.substr(0, 200 - ext.size()) + ext;
    }
    return n;
}

struct Copy {
    std::string guest_path;   // the file being dragged
    std::string staged;       // its staged copy, relative to the guest home (scp source)
    std::string name;         // the file name on Windows (unique within the drag)
    uint64_t bytes = 0;
};
struct Plan {
    std::string id;
    std::vector<std::string> direct;   // Windows paths of files on shared drives, dropped as they are
    std::vector<Copy> copies;
    uint64_t copy_bytes = 0;
    size_t skipped = 0;                // folders not on a shared drive, files over the size limit
    bool empty() const { return direct.empty() && copies.empty(); }
};

inline std::string staging_dir() { return "Library/Caches/WSM/drag"; }

// drives: the shared drive letters ("C", "D"), empty when sharing is off. share_root: "/Users/wsm/Windows".
inline Plan plan(const Offer& o, const std::string& share_root, const std::vector<std::string>& drives,
                 uint64_t max_copy_bytes = kMaxCopyBytes) {
    Plan p;
    p.id = o.id;
    std::set<std::string> used;   // lower-case names already taken
    auto lower = [](std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
    for (const auto& f : o.files) {
        std::string win, drive;
        if (companion::guest_to_windows_path(f.path, share_root, win, &drive)) {
            bool shared = false;
            for (const auto& d : drives) shared |= d.size() == 1 && std::toupper(static_cast<unsigned char>(d[0])) == drive[0];
            if (shared && win.size() > 3) { p.direct.push_back(win); continue; }
        }
        if (f.dir || p.copy_bytes + f.bytes > max_copy_bytes) { ++p.skipped; continue; }
        Copy c;
        c.guest_path = f.path;
        c.staged = staging_dir() + "/" + o.id + "/" + std::to_string(p.copies.size());
        c.bytes = f.bytes;
        std::string name = windows_safe_name(f.path);
        if (used.count(lower(name))) {
            const size_t dot = name.rfind('.');
            const std::string stem = dot != std::string::npos && dot > 0 ? name.substr(0, dot) : name;
            const std::string ext = dot != std::string::npos && dot > 0 ? name.substr(dot) : std::string();
            for (int k = 2; used.count(lower(name)); ++k) name = stem + " (" + std::to_string(k) + ")" + ext;
        }
        used.insert(lower(name));
        c.name = name;
        p.copy_bytes += f.bytes;
        p.copies.push_back(std::move(c));
    }
    return p;
}

inline std::string sh_quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "'\\''"; else o += c; }
    return o + "'";
}

// One shell command (zsh or sh) that stages every copy: older staging folders (an hour or more) go,
// then a hard link (same volume: instant, no space) or else a copy of each file. Empty without copies.
inline std::string stage_command(const Plan& p) {
    if (p.copies.empty() || !id_valid(p.id)) return {};
    const std::string root = "\"$HOME\"/" + staging_dir(), dir = root + "/" + p.id;
    std::string cmd = "mkdir -p " + root + " && find " + root + " -mindepth 1 -maxdepth 1 -mmin +60 -exec rm -rf {} + ; mkdir -p " + dir;
    for (const auto& c : p.copies) {
        const std::string dst = "\"$HOME\"/" + c.staged;
        cmd += " && { ln -f " + sh_quote(c.guest_path) + " " + dst + " 2>/dev/null || cp " + sh_quote(c.guest_path) + " " + dst + "; }";
    }
    return cmd;
}

inline std::string unstage_command(const Plan& p) {
    return id_valid(p.id) ? "rm -rf \"$HOME\"/" + staging_dir() + "/" + p.id : std::string();
}

}  // namespace wsm::runtime::macdrag
