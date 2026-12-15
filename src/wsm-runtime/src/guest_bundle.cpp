// The WSM guest payload, host side. See guest_bundle.hpp and docs/guest-bundle.md.
#include "guest_bundle.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "wsm/mini_json.hpp"

namespace wsm::runtime::guestbundle {
namespace fs = std::filesystem;
namespace mj = wsm::runtime::mj;

namespace {
// UTF-8 <-> path without the C++20-deprecated u8path.
fs::path P(const std::string& s) {
#if defined(__cpp_char8_t)
    return fs::path(std::u8string(s.begin(), s.end()));
#else
    return P(s);
#endif
}
std::string S(const fs::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

void set_err(std::string* err, const std::string& e) { if (err) *err = e; }

bool all_digits(const std::string& s) {
    return !s.empty() && s.size() <= 9 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

bool read_file(const std::string& path, std::string& out, size_t max) {
    std::ifstream f(P(path), std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return out.size() <= max;
}

std::string jbool(bool b) { return b ? "true" : "false"; }
}  // namespace

// ---------------------------------------------------------------- versions
bool parse_version(const std::string& s, Version& out) {
    if (s.empty() || s.size() > 64) return false;
    std::string core = s, pre;
    size_t dash = s.find('-');
    if (dash != std::string::npos) {
        core = s.substr(0, dash);
        pre = s.substr(dash + 1);
        if (pre.empty()) return false;
        for (unsigned char c : pre)
            if (!(std::isalnum(c) || c == '.')) return false;
    }
    std::string part[3];
    size_t k = 0, start = 0;
    for (size_t i = 0; i <= core.size(); ++i) {
        if (i == core.size() || core[i] == '.') {
            if (k >= 3) return false;
            part[k++] = core.substr(start, i - start);
            start = i + 1;
        }
    }
    if (k != 3 || !all_digits(part[0]) || !all_digits(part[1]) || !all_digits(part[2])) return false;
    out.major = std::stoi(part[0]);
    out.minor = std::stoi(part[1]);
    out.patch = std::stoi(part[2]);
    out.pre = pre;
    return true;
}

std::optional<int> compare_versions(const std::string& a, const std::string& b) {
    Version x, y;
    if (!parse_version(a, x) || !parse_version(b, y)) return std::nullopt;
    auto cmp = [](int p, int q) { return p < q ? -1 : p > q ? 1 : 0; };
    if (int c = cmp(x.major, y.major)) return c;
    if (int c = cmp(x.minor, y.minor)) return c;
    if (int c = cmp(x.patch, y.patch)) return c;
    // wsmg: a release is "~", which sorts after every pre-release tag ([0-9A-Za-z.] are all below '~').
    std::string p = x.pre.empty() ? "~" : x.pre, q = y.pre.empty() ? "~" : y.pre;
    return p < q ? -1 : p > q ? 1 : 0;
}

// ---------------------------------------------------------------- sha256 (FIPS 180-4)
namespace {
constexpr uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
}  // namespace

Sha256::Sha256() : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, buf_{} {}

void Sha256::block(const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t(p[4 * i]) << 24) | (uint32_t(p[4 * i + 1]) << 16) | (uint32_t(p[4 * i + 2]) << 8) | uint32_t(p[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    total_ += len;
    while (len) {
        size_t n = std::min(len, sizeof buf_ - used_);
        std::memcpy(buf_ + used_, p, n);
        used_ += n; p += n; len -= n;
        if (used_ == sizeof buf_) { block(buf_); used_ = 0; }
    }
}

std::string Sha256::hex() {
    uint64_t bits = total_ * 8;
    unsigned char pad = 0x80;
    update(&pad, 1);
    unsigned char zero = 0;
    while (used_ != 56) update(&zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    update(len, 8);
    static const char* hexd = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint32_t v : h_)
        for (int s = 28; s >= 0; s -= 4) out += hexd[(v >> s) & 15];
    return out;
}

std::string sha256_hex(const std::string& data) {
    Sha256 s;
    s.update(data.data(), data.size());
    return s.hex();
}

std::optional<std::string> sha256_file(const std::string& path) {
    std::ifstream f(P(path), std::ios::binary);
    if (!f) return std::nullopt;
    Sha256 s;
    char buf[64 * 1024];
    while (f) {
        f.read(buf, sizeof buf);
        std::streamsize n = f.gcount();
        if (n > 0) s.update(buf, static_cast<size_t>(n));
    }
    if (f.bad()) return std::nullopt;
    return s.hex();
}

bool is_sha256_hex(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// ---------------------------------------------------------------- index + manifest
bool safe_payload_path(const std::string& p) {
    if (p.empty() || p.size() > 512 || p.front() == '/' || p.back() == '/') return false;
    for (unsigned char c : p)
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '/' || c == '+' || c == '-')) return false;
    size_t start = 0;
    while (start <= p.size()) {
        size_t j = p.find('/', start);
        std::string comp = p.substr(start, j == std::string::npos ? std::string::npos : j - start);
        if (comp.empty() || comp == "." || comp == "..") return false;
        if (j == std::string::npos) break;
        start = j + 1;
    }
    return true;
}

bool parse_index(const std::string& json, Index& out, std::string* err) {
    mj::Value v;
    if (json.size() > 64 * 1024 || !mj::parse(json, v) || !v.is_obj()) { set_err(err, "index: not a JSON object"); return false; }
    Index i;
    i.version = v.str("version");
    i.content_id = v.str("content_id");
    i.min_host_version = v.str("min_host_version");
    i.zip = v.str("zip");
    i.zip_sha256 = v.str("zip_sha256");
    double sz = v.num("zip_size", -1);
    Version tmp;
    if (!parse_version(i.version, tmp)) { set_err(err, "index: bad version"); return false; }
    if (!parse_version(i.min_host_version, tmp)) { set_err(err, "index: bad min_host_version"); return false; }
    if (!is_sha256_hex(i.content_id) || !is_sha256_hex(i.zip_sha256)) { set_err(err, "index: bad sha256"); return false; }
    if (i.zip != "wsm-guest-" + i.version + ".zip") { set_err(err, "index: unexpected zip name"); return false; }
    if (!(sz > 0 && sz < 1024.0 * 1024 * 1024) || sz != static_cast<double>(static_cast<uint64_t>(sz))) {
        set_err(err, "index: bad zip_size");
        return false;
    }
    i.zip_size = static_cast<uint64_t>(sz);
    out = i;
    return true;
}

std::string content_id(const std::vector<FileEntry>& files) {
    std::vector<const FileEntry*> v;
    for (const auto& f : files) v.push_back(&f);
    std::sort(v.begin(), v.end(), [](const FileEntry* a, const FileEntry* b) { return a->path < b->path; });
    Sha256 s;
    for (const FileEntry* f : v) {
        std::string line = f->sha256 + " " + f->mode + " " + f->path + "\n";
        s.update(line.data(), line.size());
    }
    return s.hex();
}

bool parse_manifest(const std::string& json, Manifest& out, std::string* err) {
    mj::Value v;
    if (json.size() > 4 * 1024 * 1024 || !mj::parse(json, v) || !v.is_obj()) { set_err(err, "manifest: not a JSON object"); return false; }
    Manifest m;
    m.schema = static_cast<int>(v.num("schema", 0));
    m.name = v.str("name");
    m.version = v.str("version");
    m.min_host_version = v.str("min_host_version");
    m.min_macos = v.str("min_macos");
    m.content_id = v.str("content_id");
    Version tmp;
    if (m.schema != 1 || m.name != "wsm-guest") { set_err(err, "manifest: unknown schema"); return false; }
    if (!parse_version(m.version, tmp) || !parse_version(m.min_host_version, tmp)) { set_err(err, "manifest: bad version"); return false; }
    if (!is_sha256_hex(m.content_id)) { set_err(err, "manifest: bad content_id"); return false; }
    const mj::Value* files = v.get("files");
    if (!files || !files->is_arr() || files->a.empty()) { set_err(err, "manifest: no files"); return false; }
    for (const auto& f : files->a) {
        FileEntry e;
        e.path = f.str("path");
        e.mode = f.str("mode");
        e.sha256 = f.str("sha256");
        double sz = f.num("size", -1);
        if (!safe_payload_path(e.path)) { set_err(err, "manifest: unsafe path " + e.path); return false; }
        if (e.mode != "644" && e.mode != "755") { set_err(err, "manifest: bad mode for " + e.path); return false; }
        if (!is_sha256_hex(e.sha256)) { set_err(err, "manifest: bad sha256 for " + e.path); return false; }
        if (!(sz >= 0) || sz != static_cast<double>(static_cast<uint64_t>(sz))) { set_err(err, "manifest: bad size for " + e.path); return false; }
        e.size = static_cast<uint64_t>(sz);
        if (!m.files.empty() && !(m.files.back().path < e.path)) { set_err(err, "manifest: paths not sorted/unique at " + e.path); return false; }
        if (e.path == "guest-manifest.json") { set_err(err, "manifest: lists itself"); return false; }
        m.files.push_back(std::move(e));
    }
    if (content_id(m.files) != m.content_id) { set_err(err, "manifest: content_id does not match the files"); return false; }
    out = std::move(m);
    return true;
}

std::vector<std::string> verify_payload_dir(const std::string& dir, const Manifest& m) {
    std::vector<std::string> bad;
    for (const auto& f : m.files) {
        fs::path p = P(dir) / P(f.path);
        std::error_code ec;
        auto sz = fs::file_size(p, ec);
        if (ec || sz != f.size) { bad.push_back(f.path); continue; }
        auto h = sha256_file(S(p));
        if (!h || *h != f.sha256) bad.push_back(f.path);
    }
    return bad;
}

std::string verify_zip(const std::string& zip_path, const Index& idx) {
    std::error_code ec;
    auto sz = fs::file_size(P(zip_path), ec);
    if (ec) return "guest bundle missing: " + zip_path;
    if (sz != idx.zip_size) return "guest bundle has the wrong size";
    auto h = sha256_file(zip_path);
    if (!h) return "guest bundle cannot be read";
    if (*h != idx.zip_sha256) return "guest bundle checksum mismatch";
    return {};
}

// ---------------------------------------------------------------- guest state + decision
std::string status_command() {
    // No wsmg yet (a guest from before the bundle): report "not installed" instead of failing.
    return "if [ -x \"$HOME/bin/wsmg\" ]; then \"$HOME/bin/wsmg\" status --json; else echo '{\"installed\":false}'; fi\n";
}

bool parse_status(const std::string& output, GuestStatus& out) {
    std::vector<std::string> lines;
    std::istringstream ss(output);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        if (it->empty() || it->front() != '{') continue;
        mj::Value v;
        if (!mj::parse(*it, v) || !v.is_obj() || !v.get("installed")) continue;
        GuestStatus g;
        g.reachable = true;
        g.installed = v.boolean("installed", false);
        if (g.installed) {
            g.version = v.str("version");
            g.content_id = v.str("content_id");
            g.min_host_version = v.str("min_host_version");
            g.previous = v.str("previous");
            g.built = v.boolean("built", false);
            if (const mj::Value* a = v.get("agents"); a && a->is_arr())
                for (const auto& x : a->a) if (x.is_str()) g.agents.push_back(x.s);
            Version tmp;
            if (!parse_version(g.version, tmp) || !is_sha256_hex(g.content_id)) continue;
        }
        out = g;
        return true;
    }
    return false;
}

const char* action_name(Action a) {
    switch (a) {
        case Action::None: return "none";
        case Action::Install: return "install";
        case Action::HostTooOld: return "host_too_old";
        case Action::NoBundle: return "no_bundle";
        case Action::GuestUnreachable: return "guest_unreachable";
    }
    return "none";
}

Plan decide(const std::optional<Index>& bundle, const GuestStatus& guest, const std::string& host_version, bool force) {
    if (!bundle) return {Action::NoBundle, "this WSM installation has no guest bundle"};
    auto c = compare_versions(host_version, bundle->min_host_version);
    if (!c || *c < 0) return {Action::HostTooOld, "the guest bundle needs WSM " + bundle->min_host_version + " or newer"};
    if (!guest.reachable) return {Action::GuestUnreachable, "macOS is not reachable over ssh"};
    if (!guest.installed) return {Action::Install, "not installed in the guest"};
    if (guest.content_id == bundle->content_id)
        return force ? Plan{Action::Install, "reinstall requested"} : Plan{Action::None, "up to date (" + guest.version + ")"};
    auto g = compare_versions(guest.version, bundle->version);
    if (g && *g > 0) return {Action::Install, "guest has " + guest.version + ", newer than this host's " + bundle->version + ": replacing"};
    if (g && *g == 0) return {Action::Install, "same version " + guest.version + ", different content"};
    return {Action::Install, "update " + guest.version + " -> " + bundle->version};
}

// ---------------------------------------------------------------- install
std::string inbox_rel(const Index& idx) { return "Library/Caches/WSM/inbox/" + idx.zip; }

std::string install_script(const Index& idx, const std::string& host_version, bool force) {
    Index chk;
    std::string self = "{\"version\":" + mj::quote(idx.version) + ",\"content_id\":" + mj::quote(idx.content_id) +
                       ",\"min_host_version\":" + mj::quote(idx.min_host_version) + ",\"zip\":" + mj::quote(idx.zip) +
                       ",\"zip_sha256\":" + mj::quote(idx.zip_sha256) + ",\"zip_size\":" + std::to_string(idx.zip_size) + "}";
    Version hv;
    if (!parse_index(self, chk) || !parse_version(host_version, hv)) return {};
    const std::string top = "wsm-guest-" + idx.version;
    std::string s;
    s += "set -u\n";
    s += "zip=\"$HOME/" + inbox_rel(idx) + "\"\n";
    s += "[ -f \"$zip\" ] || { echo 'wsm guest update: the bundle was not copied' >&2; exit 3; }\n";
    s += "if command -v shasum >/dev/null 2>&1; then got=$(shasum -a 256 \"$zip\" | awk '{print $1}');"
         " else got=$(sha256sum \"$zip\" | awk '{print $1}'); fi\n";
    s += "if [ \"$got\" != \"" + idx.zip_sha256 + "\" ]; then rm -f \"$zip\"; echo 'wsm guest update: bundle checksum mismatch' >&2; exit 3; fi\n";
    s += "tmp=$(mktemp -d \"${TMPDIR:-/tmp}/wsm-guest.XXXXXX\") || exit 5\n";
    s += "trap 'rm -rf \"$tmp\"; rm -f \"$zip\"' EXIT\n";
    s += "ditto -x -k \"$zip\" \"$tmp\" || { echo 'wsm guest update: cannot unpack the bundle' >&2; exit 3; }\n";
    s += "[ -f \"$tmp/" + top + "/wsmg\" ] || { echo 'wsm guest update: the bundle has no wsmg' >&2; exit 3; }\n";
    s += "rc=0\n";
    s += "/bin/sh \"$tmp/" + top + "/wsmg\" install --from \"$tmp/" + top + "\" --host-version " + host_version +
         " --expect-content-id " + idx.content_id + (force ? " --force" : "") + " || rc=$?\n";
    s += "exit $rc\n";
    return s;
}

// ---------------------------------------------------------------- daemon glue
std::optional<Index> Updater::load_index(std::string* err) const {
    std::string text;
    fs::path p = P(dir_) / "wsm-guest.json";
    if (!read_file(S(p), text, 64 * 1024)) { set_err(err, "no guest bundle index"); return std::nullopt; }
    Index i;
    if (!parse_index(text, i, err)) return std::nullopt;
    return i;
}

GuestStatus Updater::query(const Io& io) const {
    GuestStatus g;
    if (!io.exec) return g;
    std::string out;
    int rc = io.exec(status_command(), &out);
    if (rc < 0) return g;
    if (!parse_status(out, g)) { g = GuestStatus{}; g.reachable = rc == 0; }   // ran, but no wsmg answer
    return g;
}

Result Updater::update(const Io& io, bool force, Plan* plan_out, GuestStatus* guest_out) {
    std::string ierr;
    std::optional<Index> idx = load_index(&ierr);
    GuestStatus g = query(io);
    Plan p = decide(idx, g, host_, force);
    if (!idx && !ierr.empty()) p.reason = ierr;
    if (plan_out) *plan_out = p;
    if (guest_out) *guest_out = g;
    Result r;
    if (p.action != Action::Install) { r.message = p.reason; return r; }
    std::string zip = S(P(dir_) / P(idx->zip));
    if (std::string e = verify_zip(zip, *idx); !e.empty()) { r.message = e; last_ = r; return r; }
    std::string script = install_script(*idx, host_, force);
    if (script.empty()) { r.message = "invalid host version"; last_ = r; return r; }
    r.ran = true;
    if (!io.copy || !io.copy(zip, inbox_rel(*idx))) { r.exit_code = -1; r.message = "could not copy the bundle to macOS"; last_ = r; return r; }
    std::string out;
    r.exit_code = io.exec ? io.exec(script, &out) : -1;
    // The last non-empty output line is the summary ("wsmg: installed 0.3.0", or the error).
    std::string lastl;
    std::istringstream ss(out);
    for (std::string l; std::getline(ss, l);) { if (!l.empty() && l.back() == '\r') l.pop_back(); if (!l.empty()) lastl = l; }
    r.message = r.exit_code == 0 ? "installed " + idx->version : (lastl.empty() ? "install failed" : lastl);
    if (r.message.size() > 300) r.message.resize(300);
    last_ = r;
    return r;
}

std::string Updater::doc(const std::optional<Index>& idx, const GuestStatus& g, const Plan& p) const {
    std::string o = "{\"host_version\":" + mj::quote(host_) + ",\"bundle\":";
    if (idx) o += "{\"version\":" + mj::quote(idx->version) + ",\"content_id\":" + mj::quote(idx->content_id) +
                  ",\"min_host_version\":" + mj::quote(idx->min_host_version) + "}";
    else o += "null";
    o += ",\"guest\":{\"reachable\":" + jbool(g.reachable) + ",\"installed\":" + jbool(g.installed);
    if (g.installed) {
        o += ",\"version\":" + mj::quote(g.version) + ",\"content_id\":" + mj::quote(g.content_id) +
             ",\"previous\":" + (g.previous.empty() ? std::string("null") : mj::quote(g.previous)) + ",\"built\":" + jbool(g.built) + ",\"agents\":[";
        for (size_t i = 0; i < g.agents.size(); ++i) o += (i ? "," : "") + mj::quote(g.agents[i]);
        o += "]";
    }
    o += "},\"action\":" + mj::quote(action_name(p.action)) + ",\"reason\":" + mj::quote(p.reason) + ",\"last\":";
    if (last_) o += "{\"ran\":" + jbool(last_->ran) + ",\"exit_code\":" + std::to_string(last_->exit_code) + ",\"message\":" + mj::quote(last_->message) + "}";
    else o += "null";
    return o + "}";
}

std::string Updater::status_json(const Io& io) const {
    std::string ierr;
    std::optional<Index> idx = load_index(&ierr);
    GuestStatus g = query(io);
    Plan p = decide(idx, g, host_, false);
    if (!idx && !ierr.empty()) p.reason = ierr;
    return doc(idx, g, p);
}

std::optional<ApiResponse> Updater::handle_api(const std::string& method, const std::string& path, const std::string& body,
                                               const Io& io) {
    if (path == "/api/guest/status") {
        if (method != "GET") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        return ApiResponse{200, status_json(io)};
    }
    if (path == "/api/guest/update") {
        if (method != "POST") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        bool force = false;
        if (!body.empty()) {
            mj::Value v;
            if (!mj::parse(body, v) || !v.is_obj()) return ApiResponse{400, "{\"ok\":false,\"error\":\"bad json\"}"};
            force = v.boolean("force", false);
        }
        Plan p;
        GuestStatus g;
        Result r = update(io, force, &p, &g);
        int status = 200;
        if (p.action == Action::GuestUnreachable) status = 503;
        else if (p.action == Action::NoBundle) status = 404;
        else if (p.action == Action::HostTooOld) status = 409;
        else if (r.ran && r.exit_code != 0) status = 500;
        else if (p.action == Action::Install && !r.ran) status = 500;   // bundle failed its check
        // Report the guest as it is now (after an install).
        if (r.ran && r.exit_code == 0) { g = query(io); p = decide(load_index(), g, host_, false); }
        return ApiResponse{status, doc(load_index(), g, p)};
    }
    return std::nullopt;
}

// ---------------------------------------------------------------- async
AsyncUpdater::~AsyncUpdater() { wait(); }

void AsyncUpdater::wait() {
    std::thread t;
    { std::lock_guard<std::mutex> lk(mu_); t = std::move(worker_); }
    if (t.joinable()) t.join();
}

bool AsyncUpdater::start(const Io& io, Job job, int64_t now_ms) {
    bool expected = false;
    if (!busy_.compare_exchange_strong(expected, true)) return false;
    std::thread old;
    { std::lock_guard<std::mutex> lk(mu_); old = std::move(worker_); }
    if (old.joinable()) old.join();                 // finished already (busy_ was false)
    std::thread t([this, io, job, now_ms] {
        std::string d;
        std::optional<Result> res;
        if (job == Job::Check) {
            std::string ierr;
            std::optional<Index> idx = up_.load_index(&ierr);
            GuestStatus g = up_.query(io);
            Plan p = decide(idx, g, up_.host_version(), false);
            if (!idx && !ierr.empty()) p.reason = ierr;
            d = up_.doc(idx, g, p);
        } else {
            Plan p;
            GuestStatus g;
            Result r = up_.update(io, job == Job::ForceUpdate, &p, &g);
            if (r.ran) res = r;
            if (r.ran && r.exit_code == 0) { g = up_.query(io); p = decide(up_.load_index(), g, up_.host_version(), false); }
            else if (!r.ran && p.action == Action::Install) p.reason = r.message;   // the bundle failed its check
            d = up_.doc(up_.load_index(), g, p);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            doc_ = std::move(d);
            checked_ms_ = now_ms;
            if (res) last_ = res;
        }
        busy_.store(false);
    });
    std::lock_guard<std::mutex> lk(mu_);
    worker_ = std::move(t);
    return true;
}

std::optional<Result> AsyncUpdater::last_result() const {
    std::lock_guard<std::mutex> lk(mu_);
    return last_;
}

std::string AsyncUpdater::status_json() const {
    std::string d;
    int64_t at = 0;
    { std::lock_guard<std::mutex> lk(mu_); d = doc_; at = checked_ms_; }
    if (d.empty()) {
        d = "{\"host_version\":" + mj::quote(up_.host_version()) +
            ",\"bundle\":null,\"guest\":{\"reachable\":false,\"installed\":false},\"action\":\"unknown\",\"reason\":\"not checked yet\",\"last\":null}";
    }
    d.pop_back();   // the closing brace
    return d + ",\"busy\":" + jbool(busy_.load()) + ",\"checked_ms\":" + std::to_string(at) + "}";
}

std::optional<ApiResponse> AsyncUpdater::handle_api(const std::string& method, const std::string& path, const std::string& body,
                                                    const Io& io, int64_t now_ms) {
    if (path == "/api/guest/status") {
        if (method != "GET") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        return ApiResponse{200, status_json()};
    }
    if (path == "/api/guest/check" || path == "/api/guest/update") {
        if (method != "POST") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        Job job = Job::Check;
        if (path == "/api/guest/update") {
            bool force = false;
            if (!body.empty()) {
                mj::Value v;
                if (!mj::parse(body, v) || !v.is_obj()) return ApiResponse{400, "{\"ok\":false,\"error\":\"bad json\"}"};
                force = v.boolean("force", false);
            }
            job = force ? Job::ForceUpdate : Job::Update;
        }
        if (!start(io, job, now_ms)) return ApiResponse{409, "{\"ok\":false,\"error\":\"busy\"}"};
        return ApiResponse{202, "{\"ok\":true,\"started\":true}"};
    }
    return std::nullopt;
}

}  // namespace wsm::runtime::guestbundle
