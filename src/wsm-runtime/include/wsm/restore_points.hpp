#pragma once
// Restore points and clones (docs/snapshots.md): the pure logic, with no OS dependencies so it is unit
// tested by wsm_restore_points_tests. The OS side (qemu-img, files, journal I/O) is SnapshotManager.
//
// Design in one paragraph: a restore point is an *internal qcow2 snapshot* of disk.qcow2 taken while the
// VM is shut down (qemu-img snapshot -c/-a/-d), plus sidecar copies of OVMF_VARS.fd and opencore.qcow2
// (tiny). Everything stays in one image, so compact/template/clone keep working and nothing is ever
// renamed over the 50 GB disk. Crash safety: every operation is written to a journal first, and every
// step is idempotent, so recovery just runs the operation again.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace wsm::runtime::rp {

inline constexpr uint64_t kGiB = 1024ull * 1024 * 1024;
inline constexpr uint64_t kMiB = 1024ull * 1024;

// ---------------------------------------------------------------- naming

// Lower-case, [a-z0-9-], at most `max` chars, never empty ("untitled").
inline std::string slugify(const std::string& s, size_t max = 32) {
    std::string out;
    bool dash = true;   // swallow leading dashes
    for (unsigned char c : s) {
        if (std::isalnum(c)) { out.push_back(static_cast<char>(std::tolower(c))); dash = false; }
        else if (!dash) { out.push_back('-'); dash = true; }
        if (out.size() >= max) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? "untitled" : out;
}

// The tag stored in the qcow2 snapshot table. "wsm-" + 8-digit sequence: sorts by creation, can't clash
// with a user's name, and never needs escaping on a command line.
inline std::string qcow2_tag(uint32_t seq) {
    char b[24];
    std::snprintf(b, sizeof(b), "wsm-%08u", seq);
    return b;
}
inline bool parse_qcow2_tag(const std::string& tag, uint32_t& seq) {
    if (tag.size() != 12 || tag.rfind("wsm-", 0) != 0) return false;
    uint64_t v = 0;
    for (size_t i = 4; i < tag.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(tag[i]))) return false;
        v = v * 10 + static_cast<uint64_t>(tag[i] - '0');
    }
    seq = static_cast<uint32_t>(v);
    return true;
}

// A display name from the user's text: trimmed, control characters dropped, 60 chars. Empty -> `fallback`.
inline std::string clean_label(const std::string& s, const std::string& fallback, size_t max = 60) {
    std::string out;
    for (unsigned char c : s) if (c >= 0x20 && c != 0x7f && c != '"' && c != '\\') out.push_back(static_cast<char>(c));
    size_t a = out.find_first_not_of(' '), b = out.find_last_not_of(' ');
    out = a == std::string::npos ? "" : out.substr(a, b - a + 1);
    if (out.size() > max) out.resize(max);
    return out.empty() ? fallback : out;
}

// "Before update", "Before repair", ... kinds. manual points are never removed automatically.
enum class Kind { Manual, Auto };
inline const char* kind_name(Kind k) { return k == Kind::Auto ? "auto" : "manual"; }
inline Kind parse_kind(const std::string& s) { return s == "auto" ? Kind::Auto : Kind::Manual; }

// ---------------------------------------------------------------- the list

struct Point {
    uint32_t seq = 0;            // from the qcow2 tag
    std::string name;            // display name
    std::string notes;
    Kind kind = Kind::Manual;
    std::string reason;          // auto points: "update", "repair", "restore", "risky"
    int64_t created = 0;         // unix seconds
    uint64_t disk_bytes = 0;     // size of disk.qcow2 on the host when the point was taken
    bool in_image = true;        // the tag exists in disk.qcow2 (false: sidecar entry without a snapshot)
};

// ---------------------------------------------------------------- retention

// Auto points to delete so that at most `max_auto` remain: the oldest first. Manual points never count
// and are never chosen. `max_auto` < 0 means keep everything; 0 deletes every auto point.
inline std::vector<uint32_t> select_for_retention(const std::vector<Point>& points, int max_auto) {
    std::vector<const Point*> autos;
    for (const auto& p : points) if (p.kind == Kind::Auto) autos.push_back(&p);
    std::sort(autos.begin(), autos.end(), [](const Point* a, const Point* b) {
        return a->created != b->created ? a->created < b->created : a->seq < b->seq;
    });
    std::vector<uint32_t> out;
    if (max_auto < 0) return out;
    const size_t keep = static_cast<size_t>(max_auto);
    for (size_t i = 0; autos.size() > keep && i < autos.size() - keep; ++i) out.push_back(autos[i]->seq);
    return out;
}

// ---------------------------------------------------------------- space

struct SpaceInfo {
    uint64_t disk_file_bytes = 0;    // disk.qcow2 on the host now
    uint64_t disk_virtual_bytes = 0;
    uint64_t free_bytes = 0;         // free on the drive that holds the VM
    uint64_t reserve_bytes = 0;      // what must stay free after the operation
};

inline constexpr uint64_t kDefaultReserve = 8 * kGiB;

// A restore point costs almost nothing when it is made (snapshot table + the two sidecar files), but every
// block the Mac changes afterwards is *added* to the image because the old one is kept. So the safe test is:
// after creating it, the drive must still have `reserve` free for that growth.
inline uint64_t create_cost_estimate(uint64_t sidecar_bytes) { return 2 * kMiB + sidecar_bytes; }

inline bool can_create(uint64_t free_bytes, uint64_t sidecar_bytes, uint64_t reserve, std::string* why = nullptr) {
    const uint64_t need = create_cost_estimate(sidecar_bytes) + reserve;
    if (free_bytes >= need) return true;
    if (why) *why = "Only " + std::to_string(free_bytes / kMiB) + " MB is free on this drive; at least " +
                    std::to_string(need / kMiB) + " MB is needed so the Mac keeps room to grow. Delete a restore point or free up space.";
    return false;
}

// Growth of the disk image since a point was taken: an upper-bound-ish estimate of the space that point is
// holding (old data kept because the point needs it). The image never shrinks, so it never goes below 0.
inline uint64_t grown_since(uint64_t disk_bytes_now, uint64_t disk_bytes_at_create) {
    return disk_bytes_now > disk_bytes_at_create ? disk_bytes_now - disk_bytes_at_create : 0;
}

// Restoring/deleting changes only metadata; it needs a little scratch space for the refcount tables.
inline bool can_restore(uint64_t free_bytes, std::string* why = nullptr) {
    const uint64_t need = 256 * kMiB;
    if (free_bytes >= need) return true;
    if (why) *why = "Restoring needs about 256 MB of free space on this drive.";
    return false;
}

// A clone is a full, flattened copy: the allocated size of the source (no snapshots), plus the reserve.
inline bool can_clone(uint64_t source_allocated_bytes, uint64_t free_bytes, uint64_t reserve, std::string* why = nullptr) {
    const uint64_t need = source_allocated_bytes + reserve;
    if (free_bytes >= need) return true;
    if (why) *why = "A clone needs about " + std::to_string(need / kGiB) + " GB free (the Mac's data plus a safety margin); " +
                    std::to_string(free_bytes / kGiB) + " GB is free.";
    return false;
}

// ---------------------------------------------------------------- qemu-img output

// One row of `qemu-img snapshot -l`:
//   ID        TAG               VM SIZE                DATE     VM CLOCK     ICOUNT
//   1         wsm-00000001      0 B   2026-12-08 23:30:00  0000:00:00.000          0
struct QemuSnapshot { std::string id, tag; int64_t unix_time = 0; };

inline bool parse_snapshot_line(const std::string& line, QemuSnapshot& out) {
    // tokens: id tag size-number size-unit date time clock [icount]
    std::vector<std::string> t;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        size_t j = i;
        while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j]))) ++j;
        if (j > i) t.push_back(line.substr(i, j - i));
        i = j;
    }
    if (t.size() < 6) return false;
    if (!std::isdigit(static_cast<unsigned char>(t[0][0]))) return false;
    // date is the token that looks like YYYY-MM-DD, followed by HH:MM:SS
    for (size_t k = 2; k + 1 < t.size(); ++k) {
        int y, mo, d, h, mi, s;
        if (std::sscanf(t[k].c_str(), "%d-%d-%d", &y, &mo, &d) == 3 && t[k].size() == 10 &&
            std::sscanf(t[k + 1].c_str(), "%d:%d:%d", &h, &mi, &s) == 3) {
            // days from civil (Howard Hinnant); the time is the host's local time as printed, treated as is.
            const int yy = y - (mo <= 2);
            const int era = (yy >= 0 ? yy : yy - 399) / 400;
            const unsigned yoe = static_cast<unsigned>(yy - era * 400);
            const unsigned doy = static_cast<unsigned>((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
            const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
            out.id = t[0]; out.tag = t[1];
            out.unix_time = days * 86400 + h * 3600 + mi * 60 + s;
            return true;
        }
    }
    return false;
}

inline std::vector<QemuSnapshot> parse_snapshot_list(const std::string& text) {
    std::vector<QemuSnapshot> v;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t e = text.find('\n', pos);
        std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        QemuSnapshot s;
        if (parse_snapshot_line(line, s)) v.push_back(s);
        if (e == std::string::npos) break;
        pos = e + 1;
    }
    return v;
}

// `qemu-img convert -p` prints "    (12.34/100%)" with carriage returns; the last one seen, or -1.
inline double parse_progress(const std::string& chunk) {
    double last = -1;
    size_t p = 0;
    while ((p = chunk.find('(', p)) != std::string::npos) {
        double v = 0;
        if (std::sscanf(chunk.c_str() + p, "(%lf/100%%)", &v) == 1) last = v;
        ++p;
    }
    return last;
}

// "disk size" / "virtual size" in bytes out of `qemu-img info --output=json`: reads `"key": N`.
inline uint64_t json_uint(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return 0;
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return 0;
    ++p;
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
    return std::strtoull(json.c_str() + p, nullptr, 10);
}

// The LAST `"key": N` of the text: in `qemu-img info --output=json` the image itself comes after its
// "children" (the file node), so the last "virtual-size" / "actual-size" is the image's.
inline uint64_t json_uint_last(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.rfind(k);
    if (p == std::string::npos) return 0;
    return json_uint(json.substr(p), key);
}

// ---------------------------------------------------------------- journal

// One operation at a time, recorded *before* anything changes. `step` advances only after a step is
// finished; every step is safe to run again, so recovery re-runs from the recorded op.
struct Journal {
    std::string op;          // "create" | "restore" | "delete" | "activate" | "clone"
    uint32_t seq = 0;        // create/restore/delete: the point
    std::string a, b, c;     // activate: from-dir, to-dir, parked-dir; clone: source, destination
    std::string step;        // free text of the last finished step ("started", "snapshot", "sidecar", ...)
};

inline std::string journal_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
        else if (c == '\n') o += "\\n";
        else if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c);
    }
    return o;
}
inline std::string journal_to_json(const Journal& j) {
    return "{\"op\":\"" + journal_escape(j.op) + "\",\"seq\":" + std::to_string(j.seq) + ",\"a\":\"" + journal_escape(j.a) +
           "\",\"b\":\"" + journal_escape(j.b) + "\",\"c\":\"" + journal_escape(j.c) + "\",\"step\":\"" + journal_escape(j.step) + "\"}";
}
inline std::string json_string(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return "";
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return "";
    p = json.find('"', p);
    if (p == std::string::npos) return "";
    std::string o;
    for (++p; p < json.size() && json[p] != '"'; ++p) {
        if (json[p] == '\\' && p + 1 < json.size()) {
            ++p;
            o.push_back(json[p] == 'n' ? '\n' : json[p]);
        } else o.push_back(json[p]);
    }
    return o;
}
inline bool journal_from_json(const std::string& s, Journal& j) {
    if (s.find("\"op\"") == std::string::npos) return false;
    j.op = json_string(s, "op");
    j.seq = static_cast<uint32_t>(json_uint(s, "seq"));
    j.a = json_string(s, "a"); j.b = json_string(s, "b"); j.c = json_string(s, "c");
    j.step = json_string(s, "step");
    return !j.op.empty();
}

// What recovery does for an interrupted operation.
enum class Recovery { Nothing, RedoCreate, RedoRestore, RedoDelete, RedoActivate, DropPartialClone, Unknown };

inline Recovery plan_recovery(const Journal& j) {
    if (j.op == "create") return Recovery::RedoCreate;     // re-run: skips if the tag already exists
    if (j.op == "restore") return Recovery::RedoRestore;   // snapshot -a is idempotent
    if (j.op == "delete") return Recovery::RedoDelete;     // missing tag = already done
    if (j.op == "activate") return Recovery::RedoActivate;
    if (j.op == "clone") return Recovery::DropPartialClone; // never finished: the half copy is removed
    return Recovery::Unknown;
}

// activate = (1) wsm-default -> parked, (2) chosen -> wsm-default. Where did a crash stop?
// Returns the step still to do: 0 nothing (done), 1 start from the beginning, 2 only the second rename,
// -1 inconsistent (leave everything, report it).
inline int activate_resume_step(bool default_exists, bool chosen_exists, bool parked_exists) {
    if (default_exists && chosen_exists && !parked_exists) return 1;    // nothing happened yet
    if (!default_exists && chosen_exists && parked_exists) return 2;    // first rename done
    if (default_exists && !chosen_exists && parked_exists) return 0;    // both done
    return -1;
}

// ---------------------------------------------------------------- clone / vm.toml

// Locally administered unicast MAC (first octet 0x52 like the original) from 3 random bytes.
inline std::string mac_from_bytes(uint8_t b0, uint8_t b1, uint8_t b2) {
    char b[24];
    std::snprintf(b, sizeof(b), "52:54:00:%02x:%02x:%02x", b0, b1, b2);
    return b;
}

// vm.toml for a copy: `name`, the absolute socket paths in extra_args, [network] mac and ssh_port (an empty
// mac / a port <= 0 keeps the current one, which is what a plain directory swap wants).
// Text-level so everything else (comments, ordering, quoting) is untouched. `old_dir`/`new_dir` are the VM
// folders with forward slashes (the form vm.toml uses for the QMP sockets).
inline std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) { s.replace(p, from.size(), to); p += to.size(); }
    return s;
}
inline std::string retarget_vm_toml(const std::string& toml, const std::string& old_dir, const std::string& new_dir,
                                    const std::string& new_name, const std::string& new_mac, int new_ssh_port) {
    std::string out;
    bool in_network = false, top_level = true;
    size_t pos = 0;
    while (pos <= toml.size()) {
        size_t e = toml.find('\n', pos);
        std::string line = toml.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        std::string trimmed = line;
        trimmed.erase(0, trimmed.find_first_not_of(" \t"));
        if (!trimmed.empty() && trimmed[0] == '[') { in_network = trimmed.rfind("[network]", 0) == 0; top_level = false; }
        line = replace_all(line, old_dir, new_dir);
        const bool cr = !line.empty() && line.back() == '\r';
        const std::string eol = cr ? "\r" : "";
        if (cr) line.pop_back();
        if (top_level && trimmed.rfind("name", 0) == 0 && trimmed.find('=') != std::string::npos &&
            trimmed.compare(0, 4, "name") == 0 && (trimmed.size() == 4 || trimmed[4] == ' ' || trimmed[4] == '='))
            line = "name = \"" + new_name + "\"";
        else if (in_network && !new_mac.empty() && trimmed.rfind("mac", 0) == 0 && trimmed.find('=') != std::string::npos)
            line = "mac = \"" + new_mac + "\"";
        else if (in_network && new_ssh_port > 0 && trimmed.rfind("ssh_port", 0) == 0 && trimmed.find('=') != std::string::npos)
            line = "ssh_port = " + std::to_string(new_ssh_port);
        out += line + eol;
        if (e == std::string::npos) break;
        out.push_back('\n');
        pos = e + 1;
    }
    return out;
}

// Clone directory name: wsm-clone-<slug>, made unique against `existing` directory names.
inline std::string clone_dir_name(const std::string& label, const std::vector<std::string>& existing) {
    const std::string base = "wsm-clone-" + slugify(label, 24);
    auto taken = [&](const std::string& n) { return std::find(existing.begin(), existing.end(), n) != existing.end(); };
    if (!taken(base)) return base;
    for (int i = 2; i < 1000; ++i) if (!taken(base + "-" + std::to_string(i))) return base + "-" + std::to_string(i);
    return base + "-x";
}

// Only these may be named on the API: the default VM or a clone made by WSM. Nothing path-like.
inline bool valid_vm_dir_name(const std::string& n) {
    if (n == "wsm-default") return true;
    if (n.rfind("wsm-clone-", 0) != 0 || n.size() > 64) return false;
    for (unsigned char c : n) if (!(std::isalnum(c) || c == '-')) return false;
    return true;
}

} // namespace wsm::runtime::rp
