#include "wsm/macfs/fs_mapping.hpp"

#include <vector>

#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/name_codec.hpp"

namespace wsm::macfs {

uint32_t errno_to_ntstatus(int e, bool not_found_is_path) {
    if (e >= 0) return nt::S_SUCCESS;
    switch (-e) {
    case lx::PERM: case lx::ACCES: return nt::S_ACCESS_DENIED;
    case lx::NOENT: return not_found_is_path ? nt::S_OBJECT_PATH_NOT_FOUND : nt::S_OBJECT_NAME_NOT_FOUND;
    case lx::BADF: return nt::S_INVALID_HANDLE;
    case lx::AGAIN: return nt::S_RETRY;
    case lx::NOMEM: return nt::S_INSUFFICIENT_RESOURCES;
    case lx::BUSY: return nt::S_SHARING_VIOLATION;
    case lx::EXIST: return nt::S_OBJECT_NAME_COLLISION;
    case lx::XDEV: return nt::S_NOT_SAME_DEVICE;
    case lx::NOTDIR: return not_found_is_path ? nt::S_OBJECT_PATH_NOT_FOUND : nt::S_NOT_A_DIRECTORY;
    case lx::ISDIR: return nt::S_FILE_IS_A_DIRECTORY;
    case lx::INVAL: case lx::BIG: case lx::RANGE: return nt::S_INVALID_PARAMETER;
    case lx::FBIG: return nt::S_FILE_TOO_LARGE;
    case lx::NOSPC: return nt::S_DISK_FULL;
    case lx::ROFS: return nt::S_MEDIA_WRITE_PROTECTED;
    case lx::MLINK: return nt::S_TOO_MANY_LINKS;
    case lx::NAMETOOLONG: return nt::S_OBJECT_NAME_INVALID;
    case lx::NOSYS: return nt::S_NOT_IMPLEMENTED;
    case lx::NOTSUP: return nt::S_NOT_SUPPORTED;
    case lx::NOTEMPTY: return nt::S_DIRECTORY_NOT_EMPTY;
    case lx::LOOP: return nt::S_REPARSE_POINT_NOT_RESOLVED;
    case lx::NODATA: return nt::S_NO_EAS_ON_FILE;
    case lx::NOTCONN: return nt::S_DEVICE_NOT_CONNECTED;
    case lx::TIMEDOUT: return nt::S_IO_TIMEOUT;
    case lx::STALE: return nt::S_FILE_INVALID;
    case lx::DQUOT: return nt::S_QUOTA_EXCEEDED;
    case lx::CANCELED: return nt::S_CANCELLED;
    default: return nt::S_IO_DEVICE_ERROR;
    }
}

namespace {
constexpr int64_t kEpochDiff = 116444736000000000LL;   // 100 ns ticks from 1601-01-01 to 1970-01-01
}

uint64_t unix_ns_to_filetime(int64_t ns) {
    int64_t t = ns / 100;
    if (ns % 100 < 0) --t;   // floor for times before 1970
    t += kEpochDiff;
    return t <= 0 ? 1 : static_cast<uint64_t>(t);   // 0 would mean "not set"; clamp anything before 1601
}

int64_t filetime_to_unix_ns(uint64_t ft) {
    if (ft > static_cast<uint64_t>(INT64_MAX)) ft = static_cast<uint64_t>(INT64_MAX);
    const int64_t t = static_cast<int64_t>(ft) - kEpochDiff;
    if (t > INT64_MAX / 100) return INT64_MAX / 100 * 100;
    if (t < INT64_MIN / 100) return INT64_MIN / 100 * 100;
    return t * 100;
}

uint32_t windows_attributes(const Attr& a, std::string_view name, const AttrPolicy& p, bool link_is_dir) {
    uint32_t r = 0;
    if (a.is_link()) {
        r |= fa::A_REPARSE_POINT;
        if (link_is_dir) r |= fa::A_DIRECTORY;
    } else if (a.is_dir()) {
        r |= fa::A_DIRECTORY;
    } else {
        r |= fa::A_ARCHIVE;
    }
    // Read-only on a directory means "customized folder" to Explorer, not "cannot write", so it is never set there.
    if (!(r & fa::A_DIRECTORY) && (p.read_only || a.nowrite() || (a.mode & 0222u) == 0)) r |= fa::A_READONLY;
    if (a.hidden_flag() || (p.hide_dotfiles && name.size() > 1 && name[0] == '.' && name != "..")) r |= fa::A_HIDDEN;
    if (r == 0) r = fa::A_NORMAL;
    return r;
}

uint32_t mode_for_readonly(uint32_t mode, bool read_only) {
    if (read_only) return mode & ~0222u;
    return mode | 0200u;
}

uint64_t allocation_size(const Attr& a, uint32_t block) {
    if (!block) block = 4096;
    return (a.size + block - 1) / block * block;
}

uint32_t lx_open_flags(uint32_t access, bool is_dir) {
    // FILE_READ_DATA 0x1, FILE_WRITE_DATA 0x2, FILE_APPEND_DATA 0x4, FILE_EXECUTE 0x20, DELETE 0x10000,
    // FILE_WRITE_ATTRIBUTES 0x100, FILE_WRITE_EA 0x10. Attribute writes go through SETATTR (path based) and need no
    // writable handle, so only data access decides the open mode: an "attributes only" open never fails on a
    // read-only file.
    constexpr uint32_t kO_RDONLY = 0, kO_WRONLY = 1, kO_RDWR = 2;
    if (is_dir) return kO_RDONLY;
    const bool rd = (access & (0x1u | 0x20u)) != 0;
    const bool wr = (access & (0x2u | 0x4u)) != 0;
    if (wr && rd) return kO_RDWR;
    if (wr) return kO_WRONLY;
    return kO_RDONLY;
}

namespace {
char16_t up(char16_t c) {
    if (c >= u'a' && c <= u'z') return static_cast<char16_t>(c - 32);
    return c;
}
bool match_at(std::u16string_view p, size_t pi, std::u16string_view n, size_t ni, int depth) {
    if (depth > 64) return false;
    while (pi < p.size()) {
        const char16_t c = p[pi];
        if (c == u'*' || c == u'<') {
            while (pi < p.size() && (p[pi] == u'*' || p[pi] == u'<')) ++pi;
            if (pi == p.size()) return true;
            for (size_t k = ni; k <= n.size(); ++k)
                if (match_at(p, pi, n, k, depth + 1)) return true;
            return false;
        }
        if (c == u'"') {   // DOS_DOT: a '.' or the end of the name
            if (ni == n.size()) { ++pi; continue; }
            if (n[ni] != u'.') return false;
            ++pi; ++ni; continue;
        }
        if (ni == n.size()) return c == u'>' && [&] { for (size_t k = pi; k < p.size(); ++k) if (p[k] != u'>' && p[k] != u'"') return false; return true; }();
        if (c == u'?' || c == u'>') { ++pi; ++ni; continue; }
        if (up(c) != up(n[ni]) && fold_key(std::u16string_view(&c, 1)) != fold_key(n.substr(ni, 1))) return false;
        ++pi; ++ni;
    }
    return ni == n.size();
}
}  // namespace

bool name_matches(std::u16string_view pattern, std::u16string_view name) {
    if (pattern.empty() || pattern == u"*" || pattern == u"*.*") return true;
    return match_at(pattern, 0, name, 0, 0);
}

namespace {
std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> v;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        if (j > i) v.push_back(p.substr(i, j - i));
        i = j + 1;
    }
    return v;
}
// Normalizes "." and ".." of a component list; false if it climbs above the start.
bool normalize(std::vector<std::string>& v) {
    std::vector<std::string> o;
    for (auto& c : v) {
        if (c == ".") continue;
        if (c == "..") { if (o.empty()) return false; o.pop_back(); continue; }
        o.push_back(c);
    }
    v.swap(o);
    return true;
}
std::string join(const std::vector<std::string>& v, size_t from = 0) {
    std::string s;
    for (size_t i = from; i < v.size(); ++i) { if (!s.empty()) s += '/'; s += v[i]; }
    return s;
}
}  // namespace

bool link_target_to_windows(const std::string& link_path, const std::string& target, const ExportRoot* roots,
                            size_t nroots, std::u16string& out, bool& absolute) {
    out.clear();
    absolute = false;
    if (target.empty()) return false;
    if (target[0] != '/') {
        // Relative: it must stay inside the volume (the link's export may be left only through another export,
        // which a relative Mac path cannot name), so check that it does not climb above the client root.
        auto base = split(parent_of(link_path));
        auto rel = split(target);
        auto full = base;
        full.insert(full.end(), rel.begin(), rel.end());
        if (!normalize(full) || full.empty()) return false;
        // Must not leave the link's own export (client root components are exports, not Mac directories).
        auto lp = split(link_path);
        if (lp.empty() || full[0] != lp[0]) return false;
        std::u16string r;
        for (size_t i = 0; i < rel.size(); ++i) {
            if (!r.empty()) r += u'\\';
            if (rel[i] == "." || rel[i] == "..") { r += rel[i] == "." ? u"." : u".."; continue; }
            auto w = mac_to_windows(rel[i]);
            if (!w) return false;
            r += *w;
        }
        out = r;
        return true;
    }
    // Absolute: find the export whose Mac path is the longest prefix of the target.
    auto tv = split(target);
    if (!normalize(tv)) return false;
    size_t best = SIZE_MAX, best_len = 0;
    for (size_t i = 0; i < nroots; ++i) {
        auto rv = split(roots[i].mac_path);
        if (roots[i].mac_path.empty() || roots[i].mac_path[0] != '/') continue;
        if (rv.size() > tv.size()) continue;
        bool ok = true;
        for (size_t k = 0; k < rv.size(); ++k) if (rv[k] != tv[k]) { ok = false; break; }
        if (ok && (best == SIZE_MAX || rv.size() > best_len)) { best = i; best_len = rv.size(); }
    }
    if (best == SIZE_MAX) return false;
    std::string client = roots[best].name;
    const std::string rest = join(tv, best_len);
    if (!rest.empty()) client += "/" + rest;
    auto w = mac_path_to_windows(client);
    if (!w) return false;
    out = *w;
    absolute = true;
    return true;
}

bool windows_target_to_mac(const std::string& link_path, std::u16string_view target, const ExportRoot* roots,
                           size_t nroots, std::string& out) {
    out.clear();
    if (target.empty()) return false;
    // Strip a "\??\" or "\\?\" prefix and a drive letter: an absolute target must be on this volume, and the file
    // system cannot know its own drive letter for certain, so "X:\Export\..." is accepted for any X.
    std::u16string t(target);
    for (auto& c : t) if (c == u'/') c = u'\\';
    if (t.rfind(u"\\??\\", 0) == 0 || t.rfind(u"\\\\?\\", 0) == 0) t = t.substr(4);
    if (t.size() >= 2 && t[1] == u':') t = t.substr(2);
    if (!t.empty() && t[0] == u'\\') {
        auto cp = windows_path_to_mac(t);
        if (!cp || cp->empty()) return false;
        auto v = split(*cp);
        for (size_t i = 0; i < nroots; ++i) {
            if (roots[i].name != v[0]) continue;
            if (roots[i].mac_path.empty() || roots[i].mac_path[0] != '/') return false;
            std::string r = roots[i].mac_path;
            const std::string rest = join(v, 1);
            if (!rest.empty()) { if (r.back() != '/') r += '/'; r += rest; }
            out = r;
            return true;
        }
        return false;
    }
    // Relative: translate each component; "." and ".." pass through. Check it stays in the link's export.
    std::string r;
    size_t i = 0;
    while (i <= t.size()) {
        size_t j = t.find(u'\\', i);
        if (j == std::u16string::npos) j = t.size();
        const std::u16string_view c(t.data() + i, j - i);
        if (!c.empty()) {
            std::string m;
            if (c == u"." || c == u"..") m = c == u"." ? "." : "..";
            else { auto x = windows_to_mac(c); if (!x) return false; m = *x; }
            if (!r.empty()) r += '/';
            r += m;
        }
        i = j + 1;
    }
    if (r.empty()) return false;
    auto full = split(parent_of(link_path));
    auto rel = split(r);
    full.insert(full.end(), rel.begin(), rel.end());
    auto lp = split(link_path);
    if (!normalize(full) || full.empty() || lp.empty() || full[0] != lp[0]) return false;
    out = r;
    return true;
}

}  // namespace wsm::macfs
