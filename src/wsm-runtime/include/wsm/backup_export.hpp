#pragma once
// Backups outside the PC (docs/snapshots.md, "Export and import"): the pure logic, no OS calls, unit tested by
// wsm_backup_export_tests. SnapshotManager::export_point / import_backup (restore_export.cpp) do the files and qemu-img.
//
// An export is a folder the user chose (a NAS share, a USB drive): one restore point as a stand-alone, compressed qcow2
// plus the two firmware sidecars and a manifest with SHA-256 sums. The manifest is written last, so a folder
// without a valid manifest is an unfinished export and never importable. Importing makes a new, separate Mac
// (like a clone) that the user can switch to; it never touches the active disk.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"

namespace wsm::runtime::bk {

// ---------------------------------------------------------------- SHA-256 (streaming)

class Sha256 {
public:
    Sha256() { reset(); }
    void reset() {
        static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        std::memcpy(h_, iv, sizeof(h_)); len_ = 0; fill_ = 0;
    }
    void update(const void* data, size_t n) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        len_ += n;
        while (n) {
            const size_t take = std::min(n, sizeof(buf_) - fill_);
            std::memcpy(buf_ + fill_, p, take); fill_ += take; p += take; n -= take;
            if (fill_ == sizeof(buf_)) { block(buf_); fill_ = 0; }
        }
    }
    std::string hex() {
        Sha256 c = *this;
        const uint64_t bits = c.len_ * 8;
        const uint8_t one = 0x80; c.update(&one, 1);
        const uint8_t zero = 0; while (c.fill_ != 56) c.update(&zero, 1);
        uint8_t l[8]; for (int i = 0; i < 8; ++i) l[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        c.update(l, 8);
        static const char* d = "0123456789abcdef";
        std::string out;
        for (uint32_t w : c.h_) for (int i = 3; i >= 0; --i) { const uint8_t b = static_cast<uint8_t>(w >> (8 * i)); out.push_back(d[b >> 4]); out.push_back(d[b & 15]); }
        return out;
    }
private:
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const uint8_t* p) {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = (uint32_t(p[4*i]) << 24) | (uint32_t(p[4*i+1]) << 16) | (uint32_t(p[4*i+2]) << 8) | p[4*i+3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3), s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], hh = h_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += hh;
    }
    uint32_t h_[8]; uint64_t len_; uint8_t buf_[64]; size_t fill_;
};

inline std::string sha256_hex(const std::string& s) { Sha256 h; h.update(s.data(), s.size()); return h.hex(); }

// ---------------------------------------------------------------- manifest

inline constexpr int kFormat = 1;
inline constexpr const char* kManifestName = "manifest.json";
inline constexpr const char* kStateName = "export-state.json";
inline constexpr const char* kDiskName = "disk.qcow2";

struct FileEntry { std::string name; uint64_t bytes = 0; std::string sha256; bool operator==(const FileEntry&) const = default; };
struct Manifest {
    int format = kFormat;
    uint32_t seq = 0;
    std::string name, notes, kind, wsm_version;
    int64_t created = 0, exported = 0;
    uint64_t disk_virtual_bytes = 0;
    std::vector<FileEntry> files;
    bool operator==(const Manifest&) const = default;
};

// File names inside an export: plain names only (no separators, no "..", no drive letters).
inline bool safe_file_name(const std::string& n) {
    if (n.empty() || n.size() > 100 || n == "." || n == "..") return false;
    for (unsigned char c : n) if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
    return true;
}
inline bool valid_sha(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

inline std::string manifest_to_json(const Manifest& m) {
    std::string o = "{\"format\":" + std::to_string(m.format) + ",\"seq\":" + std::to_string(m.seq) + ",\"name\":" + mj::quote(m.name) +
        ",\"notes\":" + mj::quote(m.notes) + ",\"kind\":" + mj::quote(m.kind) + ",\"wsm_version\":" + mj::quote(m.wsm_version) +
        ",\"created\":" + std::to_string(m.created) + ",\"exported\":" + std::to_string(m.exported) +
        ",\"disk_virtual_bytes\":" + std::to_string(m.disk_virtual_bytes) + ",\"files\":[";
    for (size_t i = 0; i < m.files.size(); ++i)
        o += std::string(i ? "," : "") + "{\"name\":" + mj::quote(m.files[i].name) + ",\"bytes\":" + std::to_string(m.files[i].bytes) + ",\"sha256\":\"" + m.files[i].sha256 + "\"}";
    return o + "]}";
}

// Strict: a manifest that names a path outside the folder, repeats a file, lacks the disk or has a bad hash is refused.
inline bool manifest_from_json(const std::string& text, Manifest& out, std::string& err) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) { err = "not a WSM backup manifest"; return false; }
    Manifest m;
    m.format = static_cast<int>(v.num("format", 0));
    if (m.format != kFormat) { err = "this backup was made by a newer or unknown WSM (format " + std::to_string(m.format) + ")"; return false; }
    m.seq = static_cast<uint32_t>(v.num("seq", 0)); m.name = v.str("name"); m.notes = v.str("notes"); m.kind = v.str("kind"); m.wsm_version = v.str("wsm_version");
    m.created = static_cast<int64_t>(v.num("created", 0)); m.exported = static_cast<int64_t>(v.num("exported", 0));
    m.disk_virtual_bytes = static_cast<uint64_t>(v.num("disk_virtual_bytes", 0));
    auto* files = v.get("files");
    if (!files || !files->is_arr() || files->a.empty() || files->a.size() > 16) { err = "manifest lists no files"; return false; }
    bool disk = false;
    for (auto& f : files->a) {
        FileEntry e{f.str("name"), static_cast<uint64_t>(f.num("bytes", 0)), f.str("sha256")};
        if (!safe_file_name(e.name)) { err = "manifest names an unsafe file"; return false; }
        if (!valid_sha(e.sha256)) { err = "manifest has a bad checksum for " + e.name; return false; }
        for (auto& o : m.files) if (o.name == e.name) { err = "manifest repeats " + e.name; return false; }
        if (e.name == kDiskName) disk = true;
        m.files.push_back(std::move(e));
    }
    if (!disk) { err = "manifest has no disk image"; return false; }
    out = std::move(m);
    return true;
}

// ---------------------------------------------------------------- names

inline std::string export_folder_name(uint32_t seq, const std::string& slug) {
    char b[24]; std::snprintf(b, sizeof(b), "%04u", seq);
    return "wsm-backup-" + std::string(b) + "-" + slug;
}

// A destination the user typed: absolute (drive letter or UNC share), no ".." parts, not a bare drive root of a system folder.
inline bool valid_destination(const std::string& path, std::string* why = nullptr) {
    auto no = [&](const char* w) { if (why) *why = w; return false; };
    if (path.size() < 3 || path.size() > 240) return no("Enter the full path of a folder, for example E:\\WSM backups.");
    const bool drive = path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
    const bool unc = path.rfind("\\\\", 0) == 0 && path.size() > 4 && path[2] != '\\';
    if (!drive && !unc) return no("Enter the full path of a folder, for example E:\\WSM backups, or a network share like \\\\nas\\backups.");
    for (unsigned char c : path) if (c < 0x20 || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return no("That path has characters Windows doesn't allow.");
    size_t i = 0;
    while (i <= path.size()) {
        size_t j = path.find_first_of("\\/", i); if (j == std::string::npos) j = path.size();
        if (path.compare(i, j - i, "..") == 0) return no("Leave out \"..\" from the path.");
        i = j + 1;
    }
    return true;
}
inline std::string lower_path(std::string s) { for (auto& c : s) { if (c == '/') c = '\\'; c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); } while (s.size() > 3 && s.back() == '\\') s.pop_back(); return s; }
// The destination must not sit inside the folder WSM keeps the Macs in (it would copy a disk into itself).
inline bool inside(const std::string& path, const std::string& folder) {
    const std::string p = lower_path(path), f = lower_path(folder);
    return p == f || (p.size() > f.size() && p.compare(0, f.size(), f) == 0 && p[f.size()] == '\\');
}

// ---------------------------------------------------------------- space

inline constexpr uint64_t kGiB = 1024ull * 1024 * 1024, kMiB = 1024ull * 1024;
// Export writes a compressed copy; the allocated size of the disk is an upper bound (compression usually saves a third or more).
inline uint64_t export_estimate(uint64_t disk_allocated, uint64_t sidecars) { return disk_allocated + sidecars + 64 * kMiB; }
inline bool can_export(uint64_t free_bytes, uint64_t estimate, std::string* why = nullptr) {
    if (free_bytes >= estimate + kGiB) return true;
    if (why) *why = "The backup folder's drive has " + std::to_string(free_bytes / kGiB) + " GB free; up to " + std::to_string((estimate + kGiB) / kGiB + 1) + " GB are needed.";
    return false;
}
// Import copies the files in, then needs the same space as a clone plus the user's reserve.
inline bool can_import(uint64_t total_file_bytes, uint64_t free_bytes, uint64_t reserve, std::string* why = nullptr) {
    if (free_bytes >= total_file_bytes + reserve) return true;
    if (why) *why = "Not enough free space on this PC: " + std::to_string((total_file_bytes + reserve) / kGiB + 1) + " GB are needed, " + std::to_string(free_bytes / kGiB) + " GB are free.";
    return false;
}

// ---------------------------------------------------------------- resumable export state

enum class Stage { Disk, Sidecars, Manifest, Done };
inline const char* stage_name(Stage s) { return s == Stage::Disk ? "disk" : s == Stage::Sidecars ? "sidecars" : s == Stage::Manifest ? "manifest" : "done"; }
inline Stage stage_from(const std::string& s) { return s == "sidecars" ? Stage::Sidecars : s == "manifest" ? Stage::Manifest : s == "done" ? Stage::Done : Stage::Disk; }

// export-state.json: which restore point, which stages are complete, and the finished disk's size and checksum.
struct State {
    uint32_t seq = 0;
    Stage next = Stage::Disk;
    FileEntry disk;                                      // valid once the disk stage is done
    std::vector<FileEntry> sidecars;
    bool operator==(const State&) const = default;
};
inline std::string state_to_json(const State& s) {
    std::string o = "{\"seq\":" + std::to_string(s.seq) + ",\"next\":\"" + stage_name(s.next) + "\",\"disk\":{\"bytes\":" + std::to_string(s.disk.bytes) +
                    ",\"sha256\":\"" + s.disk.sha256 + "\"},\"sidecars\":[";
    for (size_t i = 0; i < s.sidecars.size(); ++i)
        o += std::string(i ? "," : "") + "{\"name\":" + mj::quote(s.sidecars[i].name) + ",\"bytes\":" + std::to_string(s.sidecars[i].bytes) + ",\"sha256\":\"" + s.sidecars[i].sha256 + "\"}";
    return o + "]}";
}
inline bool state_from_json(const std::string& text, State& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    State s;
    s.seq = static_cast<uint32_t>(v.num("seq", 0)); s.next = stage_from(v.str("next"));
    if (auto* d = v.get("disk"); d && d->is_obj()) { s.disk.name = kDiskName; s.disk.bytes = static_cast<uint64_t>(d->num("bytes", 0)); s.disk.sha256 = d->str("sha256"); }
    if (auto* a = v.get("sidecars"); a && a->is_arr())
        for (auto& f : a->a) { FileEntry e{f.str("name"), static_cast<uint64_t>(f.num("bytes", 0)), f.str("sha256")}; if (safe_file_name(e.name) && valid_sha(e.sha256)) s.sidecars.push_back(e); }
    if (s.next != Stage::Disk && !valid_sha(s.disk.sha256)) s.next = Stage::Disk;     // a state claiming a finished disk without a checksum is not trusted
    out = std::move(s);
    return true;
}
// Whether the saved state can continue this export (same restore point), else start over.
inline Stage resume_stage(const State& saved, uint32_t seq, bool disk_file_matches) {
    if (saved.seq != seq || saved.next == Stage::Disk) return Stage::Disk;
    if (!disk_file_matches) return Stage::Disk;
    return saved.next;
}

// Verification outcome of one file against its manifest entry.
enum class Check { Ok, Missing, WrongSize, WrongHash };
inline Check check_file(bool exists, uint64_t bytes, const std::string& sha, const FileEntry& e) {
    if (!exists) return Check::Missing;
    if (bytes != e.bytes) return Check::WrongSize;
    return sha == e.sha256 ? Check::Ok : Check::WrongHash;
}

// Resumable copy (import): where to continue. A partial file longer than the source, or empty, restarts.
inline uint64_t resume_offset(uint64_t partial_bytes, uint64_t source_bytes) { return partial_bytes > 0 && partial_bytes < source_bytes ? partial_bytes : 0; }

}  // namespace wsm::runtime::bk
