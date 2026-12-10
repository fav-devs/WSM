#include "wsm/macfs/fuse_client.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/name_codec.hpp"
#include "wsm/macfs/rev_client.hpp"
#include "wsm/fuse_abi.hpp"
#include "wsm_fs_proto.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_set>

namespace wsm::macfs {

using namespace wsm::virtiofs::fuse;

namespace {
#pragma pack(push, 1)
struct InitIn36 { uint32_t major, minor, max_readahead, flags, flags2, unused[11]; };
#pragma pack(pop)
static_assert(sizeof(InitIn36) == 64, "init_in 7.36");
constexpr uint64_t FUSE_ROOT_ID = 1;
constexpr uint32_t kGetattrFh = 1;
constexpr uint32_t kRenameNoReplace = 1;
constexpr uint32_t LX_O_CREAT = 0x40, LX_O_EXCL = 0x80, LX_O_TRUNC = 0x200;

int64_t ns_of(uint64_t s, uint32_t ns) { return static_cast<int64_t>(s) * 1000000000LL + ns; }

Attr attr_from(const wsm::virtiofs::fuse::Attr& a, const wsmfs_rev_attrx* x) {
    wsm::macfs::Attr r;
    r.ino = a.ino; r.size = a.size; r.blocks = a.blocks;
    r.atime_ns = ns_of(a.atime, a.atimensec);
    r.mtime_ns = ns_of(a.mtime, a.mtimensec);
    r.ctime_ns = ns_of(a.ctime, a.ctimensec);
    r.crtime_ns = x ? ns_of(x->crtime, x->crtimensec) : r.mtime_ns;
    r.mode = a.mode; r.nlink = a.nlink; r.uid = a.uid; r.gid = a.gid;
    r.bsd_flags = x ? x->bsd_flags : 0;
    r.af = a.flags;
    return r;
}

// Reply parsing: returns payload pointer/length, or a negative Linux errno.
int reply_payload(const uint8_t* rsp, size_t len, const uint8_t*& p, size_t& plen) {
    if (len < sizeof(OutHeader)) return -lx::IO;
    OutHeader oh;
    std::memcpy(&oh, rsp, sizeof oh);
    if (oh.error > 0 || oh.error < -4095) return -lx::IO;
    if (oh.error) return oh.error;
    const size_t total = std::min<size_t>(oh.len, len);
    if (total < sizeof oh) return -lx::IO;
    p = rsp + sizeof oh;
    plen = total - sizeof oh;
    return 0;
}

size_t put_hdr(uint8_t* req, size_t total, uint32_t opcode, uint64_t unique, uint64_t nodeid) {
    InHeader h{};
    h.len = static_cast<uint32_t>(total);
    h.opcode = opcode;
    h.unique = unique;
    h.nodeid = nodeid;
    std::memcpy(req, &h, sizeof h);
    return total;
}
}  // namespace

bool Attr::nowrite() const { return (af & WSMFS_REV_AF_NOWRITE) != 0; }

std::string parent_of(const std::string& p) {
    const auto k = p.rfind('/');
    return k == std::string::npos ? std::string() : p.substr(0, k);
}
std::string leaf_of(const std::string& p) {
    const auto k = p.rfind('/');
    return k == std::string::npos ? p : p.substr(k + 1);
}
std::string join_path(const std::string& d, const std::string& n) { return d.empty() ? n : d + "/" + n; }

// ---- transports ----------------------------------------------------------------------------------------------------
int RevTransport::call(const std::function<size_t(uint8_t*, size_t)>& build, size_t rsp_cap,
                       const std::function<int(const uint8_t*, size_t)>& parse, uint32_t timeout_ms) {
    RevClient::Call c;
    int r = c_.begin(c, timeout_ms);
    if (r) return r;
    const size_t n = build(c.req, c.req_cap);
    if (!n) { c_.end(c); return -lx::INVAL; }
    r = c_.run(c, n, rsp_cap, timeout_ms);
    if (r == 0) r = parse(c.rsp, c.rsp_len);
    c_.end(c);
    return r;
}
uint64_t RevTransport::session() const { return c_.session(); }

int DirectTransport::call(const std::function<size_t(uint8_t*, size_t)>& build, size_t rsp_cap,
                          const std::function<int(const uint8_t*, size_t)>& parse, uint32_t) {
    std::lock_guard<std::mutex> g(mu_);
    const size_t n = build(req_.data(), req_.size());
    if (!n) return -lx::INVAL;
    const size_t got = h_(req_.data(), n, rsp_.data(), std::min(rsp_cap, rsp_.size()));
    return parse(rsp_.data(), got);
}

// ---- client --------------------------------------------------------------------------------------------------------
uint64_t FuseClient::steady_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

FuseClient::FuseClient(Transport& t, ClientOptions o, Clock clock) : t_(t), o_(o), clock_(std::move(clock)) {}
FuseClient::~FuseClient() = default;

ClientStats FuseClient::stats() const { std::lock_guard<std::mutex> g(mu_); return st_; }
size_t FuseClient::node_count() const { std::lock_guard<std::mutex> g(mu_); return nodes_.size(); }
uint64_t FuseClient::outstanding_lookups() const {
    std::lock_guard<std::mutex> g(mu_);
    uint64_t n = 0;
    for (auto& kv : nodes_) n += kv.second.nlookup;
    for (auto& f : forgets_) n += f.second;
    return n;
}

void FuseClient::reset_state_locked() {
    nodes_.clear();
    dirs_.clear();
    lru_.clear();
    forgets_.clear();   // the server that held these references is gone
}

int FuseClient::ensure_session() {
    const uint64_t s = t_.session();
    {
        std::lock_guard<std::mutex> g(mu_);
        if (s == session_ && inited_) return 0;
        if (s != session_) { reset_state_locked(); session_ = s; inited_ = false; }
    }
    return do_init();
}

int FuseClient::connect() {
    {
        std::lock_guard<std::mutex> g(mu_);
        session_ = t_.session();
        reset_state_locked();
        inited_ = false;
    }
    return do_init();
}

int FuseClient::do_init() {
    bool ext = false;
    const uint64_t u = next_unique();
    int r = t_.call(
        [&](uint8_t* req, size_t cap) -> size_t {
            InitIn36 in{};
            in.major = 7; in.minor = 31; in.max_readahead = 1u << 20;
            in.flags = INIT_BIG_WRITES | INIT_DO_READDIRPLUS | INIT_ASYNC_READ;
            in.flags2 = WSMFS_REV_INIT_WSM;
            const size_t total = sizeof(InHeader) + sizeof in;
            if (cap < total) return 0;
            std::memcpy(req + sizeof(InHeader), &in, sizeof in);
            return put_hdr(req, total, INIT, u, 0);
        },
        4096,
        [&](const uint8_t* rsp, size_t len) -> int {
            const uint8_t* p; size_t n;
            int e = reply_payload(rsp, len, p, n);
            if (e) return e;
            if (n < 24) return -lx::IO;
            InitOut o{};
            std::memcpy(&o, p, std::min(n, sizeof o));
            if (o.major != 7) return -lx::IO;
            ext = n >= sizeof o && (o.flags2 & WSMFS_REV_INIT_WSM) != 0;
            return 0;
        },
        o_.timeout_ms);
    if (r == 0) {
        std::lock_guard<std::mutex> g(mu_);
        wsm_ext_ = ext;
        inited_ = true;
    }
    return r;
}

uint64_t FuseClient::ttl_from(uint64_t valid_s, uint32_t valid_ns) const {
    if (!o_.use_server_ttl) return o_.attr_ttl_ms;
    const uint64_t ms = valid_s * 1000 + valid_ns / 1000000;
    return std::min<uint64_t>(ms, o_.attr_ttl_ms);
}

int FuseClient::simple(uint32_t opcode, uint64_t nodeid, const void* arg, size_t alen, const void* arg2, size_t alen2,
                       std::vector<uint8_t>* out, size_t rsp_cap) {
    const uint64_t u = next_unique();
    {
        std::lock_guard<std::mutex> g(mu_);
        st_.requests++;
    }
    return t_.call(
        [&](uint8_t* req, size_t cap) -> size_t {
            const size_t total = sizeof(InHeader) + alen + alen2;
            if (cap < total) return 0;
            if (alen) std::memcpy(req + sizeof(InHeader), arg, alen);
            if (alen2) std::memcpy(req + sizeof(InHeader) + alen, arg2, alen2);
            return put_hdr(req, total, opcode, u, nodeid);
        },
        rsp_cap,
        [&](const uint8_t* rsp, size_t len) -> int {
            if (len == 0) { if (out) out->clear(); return 0; }   // FORGET-style: no reply
            const uint8_t* p; size_t n;
            int e = reply_payload(rsp, len, p, n);
            if (e) return e;
            if (out) out->assign(p, p + n);
            return 0;
        },
        o_.timeout_ms);
}

// ---- cache ---------------------------------------------------------------------------------------------------------
void FuseClient::queue_forget_locked(uint64_t nodeid, uint64_t n) {
    if (nodeid > 1 && n) forgets_.emplace_back(nodeid, n);
}

void FuseClient::note_attr(const std::string& path, const Attr& a, uint64_t ttl_ms) {
    auto& n = nodes_[fold_key_utf8(path)];
    if (n.path.empty()) n.path = path;
    n.attr = a;
    n.negative = false;
    n.attr_exp = now() + ttl_ms;
}

void FuseClient::note_ref(const std::string& path, uint64_t nodeid, const Attr& a, uint64_t ttl_ms) {
    const std::string key = fold_key_utf8(path);
    auto& n = nodes_[key];
    if (n.path.empty()) n.path = path;
    if (n.nodeid == nodeid) n.nlookup++;
    else {
        queue_forget_locked(n.nodeid, n.nlookup);
        n.nodeid = nodeid;
        n.nlookup = 1;
    }
    n.attr = a;
    n.negative = false;
    n.attr_exp = now() + ttl_ms;
    if (n.in_lru) lru_.erase(n.lru);
    lru_.push_front(key);
    n.lru = lru_.begin();
    n.in_lru = true;
    evict_locked();
}

void FuseClient::note_negative(const std::string& path) {
    const std::string key = fold_key_utf8(path);
    auto& n = nodes_[key];
    if (n.path.empty()) n.path = path;
    n.negative = true;
    n.attr = Attr{};
    n.attr_exp = now() + o_.neg_ttl_ms;
}

void FuseClient::evict_locked() {
    while (lru_.size() > o_.max_nodes) {
        const std::string key = lru_.back();
        lru_.pop_back();
        auto it = nodes_.find(key);
        if (it == nodes_.end()) continue;
        queue_forget_locked(it->second.nodeid, it->second.nlookup);
        nodes_.erase(it);
    }
}

void FuseClient::drop_locked(const std::string& key, bool subtree) {
    auto drop_node = [&](std::unordered_map<std::string, Node>::iterator it) {
        queue_forget_locked(it->second.nodeid, it->second.nlookup);
        if (it->second.in_lru) lru_.erase(it->second.lru);
        return nodes_.erase(it);
    };
    if (auto it = nodes_.find(key); it != nodes_.end()) drop_node(it);
    dirs_.erase(key);
    if (subtree) {
        const std::string pre = key.empty() ? std::string() : key + "/";
        for (auto it = nodes_.begin(); it != nodes_.end();) {
            if (key.empty() || it->first.compare(0, pre.size(), pre) == 0) it = drop_node(it); else ++it;
        }
        for (auto it = dirs_.begin(); it != dirs_.end();) {
            if (key.empty() || it->first.compare(0, pre.size(), pre) == 0) it = dirs_.erase(it); else ++it;
        }
    }
}

void FuseClient::invalidate(const std::string& path, bool subtree) {
    std::lock_guard<std::mutex> g(mu_);
    st_.invalidations++;
    const std::string key = fold_key_utf8(path);
    if (subtree) drop_locked(key, true);
    else if (auto it = nodes_.find(key); it != nodes_.end()) { it->second.attr_exp = 0; it->second.negative = false; }
    dirs_.erase(key);                               // its own listing (if it is a directory)
    dirs_.erase(fold_key_utf8(parent_of(path)));    // and the listing that contains it
}

void FuseClient::invalidate_all() {
    std::lock_guard<std::mutex> g(mu_);
    st_.invalidations++;
    for (auto& kv : nodes_) { kv.second.attr_exp = 0; kv.second.negative = false; }
    dirs_.clear();
}

void FuseClient::flush_forgets() {
    std::vector<std::pair<uint64_t, uint64_t>> f;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (forgets_.empty()) return;
        f.swap(forgets_);
        st_.forgets += f.size();
    }
    for (size_t i = 0; i < f.size(); i += 4096) {
        const size_t n = std::min<size_t>(4096, f.size() - i);
        std::vector<uint8_t> arg(sizeof(BatchForgetIn) + n * sizeof(ForgetOne));
        BatchForgetIn b{static_cast<uint32_t>(n), 0};
        std::memcpy(arg.data(), &b, sizeof b);
        for (size_t k = 0; k < n; ++k) {
            ForgetOne o{f[i + k].first, f[i + k].second};
            std::memcpy(arg.data() + sizeof b + k * sizeof o, &o, sizeof o);
        }
        if (simple(BATCH_FORGET, 0, arg.data(), arg.size(), nullptr, 0, nullptr) != 0) {
            // lost: the server keeps a few nodes longer; harmless (it frees them when the session ends)
        }
    }
}

// ---- lookups -------------------------------------------------------------------------------------------------------
int FuseClient::lookup_remote(const std::string& path, uint64_t& nodeid, Attr& attr) {
    {
        std::lock_guard<std::mutex> g(mu_);
        st_.lookups++;
    }
    std::vector<uint8_t> out;
    int r;
    if (wsm_ext_) {
        // start from the nearest referenced ancestor
        uint64_t base = FUSE_ROOT_ID;
        std::string rest = path;
        {
            std::lock_guard<std::mutex> g(mu_);
            std::string p = parent_of(path);
            while (!p.empty()) {
                auto it = nodes_.find(fold_key_utf8(p));
                if (it != nodes_.end() && it->second.nodeid) { base = it->second.nodeid; rest = path.substr(p.size() + 1); break; }
                p = parent_of(p);
            }
        }
        r = simple(WSMFS_REV_OP_LOOKUP_PATH, base, rest.c_str(), rest.size() + 1, nullptr, 0, &out);
        if (r == -lx::NOENT && base != FUSE_ROOT_ID) {
            // the ancestor's nodeid may be stale (renamed on the Mac): retry from the root once
            r = simple(WSMFS_REV_OP_LOOKUP_PATH, FUSE_ROOT_ID, path.c_str(), path.size() + 1, nullptr, 0, &out);
        }
        if (r == 0 && out.size() < sizeof(EntryOut) + sizeof(wsmfs_rev_attrx)) r = -lx::IO;
    } else {
        uint64_t pid = FUSE_ROOT_ID;
        const std::string parent = parent_of(path), name = leaf_of(path);
        if (!parent.empty()) {
            Attr pa;
            r = resolve(parent, pid, &pa);
            if (r) return r;
        }
        r = simple(LOOKUP, pid, name.c_str(), name.size() + 1, nullptr, 0, &out);
        if (r == 0 && out.size() < sizeof(EntryOut)) r = -lx::IO;
    }
    std::lock_guard<std::mutex> g(mu_);
    if (r == -lx::NOENT) { note_negative(path); return r; }
    if (r) return r;
    EntryOut e;
    std::memcpy(&e, out.data(), sizeof e);
    wsmfs_rev_attrx x{};
    const bool hx = wsm_ext_ && out.size() >= sizeof e + sizeof x;
    if (hx) std::memcpy(&x, out.data() + sizeof e, sizeof x);
    if (e.nodeid == 0) { note_negative(path); return -lx::NOENT; }
    attr = attr_from(e.attr, hx ? &x : nullptr);
    nodeid = e.nodeid;
    if (nodeid == FUSE_ROOT_ID) { note_attr(path, attr, ttl_from(e.attr_valid, e.attr_valid_nsec)); return 0; }
    note_ref(path, nodeid, attr, ttl_from(e.attr_valid, e.attr_valid_nsec));
    return 0;
}

int FuseClient::resolve(const std::string& path, uint64_t& nodeid, Attr* attr) {
    if (path.empty()) {
        nodeid = FUSE_ROOT_ID;
        if (attr) { uint64_t ttl; return getattr_remote(FUSE_ROOT_ID, nullptr, *attr, ttl); }
        return 0;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = nodes_.find(fold_key_utf8(path));
        if (it != nodes_.end() && it->second.nodeid) {
            nodeid = it->second.nodeid;
            if (it->second.in_lru) { lru_.splice(lru_.begin(), lru_, it->second.lru); }
            if (!attr) return 0;
            if (it->second.attr_exp > now()) { *attr = it->second.attr; st_.attr_hits++; return 0; }
        }
    }
    Attr a;
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = nodes_.find(fold_key_utf8(path));
        if (it != nodes_.end()) id = it->second.nodeid;
    }
    if (id) {
        uint64_t ttl = 0;
        int r = getattr_remote(id, nullptr, a, ttl);
        if (r == 0) {
            std::lock_guard<std::mutex> g(mu_);
            note_attr(path, a, ttl);
            nodeid = id;
            if (attr) *attr = a;
            return 0;
        }
        if (r != -lx::NOENT && r != -lx::STALE) return r;
        // the node went away on the Mac: forget it and look the path up again
        std::lock_guard<std::mutex> g(mu_);
        drop_locked(fold_key_utf8(path), false);
    }
    int r = lookup_remote(path, nodeid, a);
    if (r == 0 && attr) *attr = a;
    return r;
}

int FuseClient::getattr_remote(uint64_t nodeid, const Handle* h, Attr& attr, uint64_t& ttl) {
    GetattrIn gi{};
    if (h && h->fh && !h->dir) { gi.getattr_flags = kGetattrFh; gi.fh = h->fh; }
    std::vector<uint8_t> out;
    const uint32_t op = wsm_ext_ ? WSMFS_REV_OP_GETATTRX : GETATTR;
    int r = simple(op, nodeid, &gi, sizeof gi, nullptr, 0, &out);
    if (r) return r;
    if (out.size() < sizeof(AttrOut)) return -lx::IO;
    AttrOut ao;
    std::memcpy(&ao, out.data(), sizeof ao);
    wsmfs_rev_attrx x{};
    const bool hx = wsm_ext_ && out.size() >= sizeof ao + sizeof x;
    if (hx) std::memcpy(&x, out.data() + sizeof ao, sizeof x);
    attr = attr_from(ao.attr, hx ? &x : nullptr);
    ttl = ttl_from(ao.attr_valid, ao.attr_valid_nsec);
    return 0;
}

// ---- public: metadata ----------------------------------------------------------------------------------------------
int FuseClient::stat(const std::string& path, Attr& out) {
    int r = ensure_session();
    if (r) return r;
    {
        std::lock_guard<std::mutex> g(mu_);
        const uint64_t t = now();
        auto it = nodes_.find(fold_key_utf8(path));
        if (it != nodes_.end() && it->second.attr_exp > t) {
            st_.attr_hits++;
            if (it->second.negative) return -lx::NOENT;
            out = it->second.attr;
            return 0;
        }
        if (!path.empty()) {
            auto d = dirs_.find(fold_key_utf8(parent_of(path)));
            if (d != dirs_.end() && d->second.exp > t) {
                st_.list_hits++;
                const Entry* e = find_entry_locked(d->second, leaf_of(path));
                if (e) { out = e->attr; return 0; }
                return -lx::NOENT;   // the listing is complete and recent
            }
        }
    }
    uint64_t id;
    r = resolve(path, id, &out);
    {
        bool many;
        { std::lock_guard<std::mutex> g(mu_); many = forgets_.size() >= 512; }
        if (many) flush_forgets();
    }
    return r;
}

int FuseClient::fetch_listing(const std::string& path, std::vector<Entry>& out) {
    uint64_t id;
    Attr a;
    int r = resolve(path, id, &a);
    if (r) return r;
    if (!a.is_dir()) return -lx::NOTDIR;
    OpenIn oi{};
    std::vector<uint8_t> o;
    r = simple(OPENDIR, id, &oi, sizeof oi, nullptr, 0, &o);
    if (r) return r;
    if (o.size() < sizeof(OpenOut)) return -lx::IO;
    OpenOut oo;
    std::memcpy(&oo, o.data(), sizeof oo);
    const bool x = wsm_ext_;
    const uint32_t op = x ? WSMFS_REV_OP_READDIRX : READDIRPLUS;
    uint64_t off = 0;
    std::unordered_set<std::string> seen;
    out.clear();
    uint64_t ttl = o_.attr_ttl_ms;
    for (;;) {
        ReadIn ri{};
        ri.fh = oo.fh; ri.offset = off; ri.size = 1u << 20;
        std::vector<uint8_t> buf;
        r = simple(op, id, &ri, sizeof ri, nullptr, 0, &buf, (1u << 20) + 4096);
        if (r) break;
        if (buf.empty()) break;
        size_t p = 0;
        bool progressed = false;
        const size_t pre = sizeof(EntryOut) + (x ? sizeof(wsmfs_rev_attrx) : 0);
        while (p + pre + sizeof(Dirent) <= buf.size()) {
            EntryOut e;
            std::memcpy(&e, buf.data() + p, sizeof e);
            wsmfs_rev_attrx ax{};
            if (x) std::memcpy(&ax, buf.data() + p + sizeof e, sizeof ax);
            Dirent d;
            std::memcpy(&d, buf.data() + p + pre, sizeof d);
            const size_t rec = pre + ((sizeof(Dirent) + d.namelen + 7) & ~size_t(7));
            if (d.namelen == 0 || d.namelen > 1024 || p + pre + sizeof d + d.namelen > buf.size()) { r = -lx::IO; break; }
            std::string name(reinterpret_cast<const char*>(buf.data() + p + pre + sizeof d), d.namelen);
            off = d.off;
            progressed = true;
            p += rec;
            const Attr at = attr_from(e.attr, x ? &ax : nullptr);
            if (!x) ttl = std::min<uint64_t>(ttl, ttl_from(e.attr_valid, e.attr_valid_nsec));
            if (name == "." || name == "..") continue;
            if (!x && e.nodeid) {
                std::lock_guard<std::mutex> g(mu_);
                note_ref(join_path(path, name), e.nodeid, at, ttl_from(e.attr_valid, e.attr_valid_nsec));   // READDIRPLUS took a reference
            }
            if (o_.hide_mac_metadata && is_mac_metadata(name)) continue;
            if (!seen.insert(fold_key_utf8(name)).second) continue;      // case-sensitive volume: hide later duplicates
            out.push_back(Entry{std::move(name), at});
        }
        if (r || !progressed) break;
    }
    ReleaseIn rel{};
    rel.fh = oo.fh;
    simple(RELEASEDIR, id, &rel, sizeof rel, nullptr, 0, nullptr);
    if (r) return r;
    std::lock_guard<std::mutex> g(mu_);
    auto& dir = dirs_[fold_key_utf8(path)];
    dir.entries = out;
    dir.index.clear();
    dir.exp = now() + ttl;
    return 0;
}

int FuseClient::list(const std::string& path, std::vector<Entry>& out) {
    int r = ensure_session();
    if (r) return r;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto d = dirs_.find(fold_key_utf8(path));
        if (d != dirs_.end() && d->second.exp > now()) { out = d->second.entries; st_.list_hits++; return 0; }
    }
    r = fetch_listing(path, out);
    flush_forgets();
    return r;
}

bool FuseClient::real_name(const std::string& dir, const std::string& name, std::string& out) {
    std::lock_guard<std::mutex> g(mu_);
    auto d = dirs_.find(fold_key_utf8(dir));
    if (d == dirs_.end() || d->second.exp <= now()) return false;
    const Entry* e = find_entry_locked(d->second, name);
    if (!e) return false;
    out = e->name;
    return true;
}

const Entry* FuseClient::find_entry_locked(Dir& D, const std::string& name) {
    if (D.index.empty() && !D.entries.empty()) {
        D.index.reserve(D.entries.size());
        for (uint32_t i = 0; i < D.entries.size(); ++i) D.index.emplace(fold_key_utf8(D.entries[i].name), i);
    }
    auto it = D.index.find(fold_key_utf8(name));
    return it == D.index.end() ? nullptr : &D.entries[it->second];
}

// ---- open / create -------------------------------------------------------------------------------------------------
int FuseClient::open(const std::string& path, uint32_t lx_flags, Handle& h, Attr& a) {
    int r = ensure_session();
    if (r) return r;
    uint64_t id;
    r = resolve(path, id, &a);
    if (r) return r;
    h = Handle{};
    h.nodeid = id; h.path = path; h.session = session_; h.flags = lx_flags & ~(LX_O_CREAT | LX_O_EXCL);
    if (a.is_link()) return 0;   // symlinks have no data handle; the Windows side shows them as reparse points
    h.dir = a.is_dir();
    OpenIn oi{};
    oi.flags = h.dir ? 0 : h.flags;
    std::vector<uint8_t> o;
    r = simple(h.dir ? OPENDIR : OPEN, id, &oi, sizeof oi, nullptr, 0, &o);
    if (r == -lx::NOENT || r == -lx::STALE) {
        { std::lock_guard<std::mutex> g(mu_); drop_locked(fold_key_utf8(path), false); }
        r = resolve(path, id, &a);
        if (r) return r;
        h.nodeid = id;
        r = simple(h.dir ? OPENDIR : OPEN, id, &oi, sizeof oi, nullptr, 0, &o);
    }
    if (r) return r;
    if (o.size() < sizeof(OpenOut)) return -lx::IO;
    OpenOut oo;
    std::memcpy(&oo, o.data(), sizeof oo);
    h.fh = oo.fh;
    if (!h.dir && (lx_flags & LX_O_TRUNC)) {
        std::lock_guard<std::mutex> g(mu_);
        a.size = 0;
        auto it = nodes_.find(fold_key_utf8(path));
        if (it != nodes_.end()) it->second.attr_exp = 0;
        dirs_.erase(fold_key_utf8(parent_of(path)));
    }
    return 0;
}

int FuseClient::reopen(Handle& h) {
    if (h.session == session_ && h.session == t_.session()) return 0;
    int r = ensure_session();
    if (r) return r;
    Handle nh;
    Attr a;
    r = open(h.path, h.flags & ~LX_O_TRUNC, nh, a);
    if (r) return r;
    h.nodeid = nh.nodeid; h.fh = nh.fh; h.session = nh.session;
    std::lock_guard<std::mutex> g(mu_);
    st_.reopens++;
    return 0;
}

int FuseClient::create(const std::string& path, uint32_t mode, uint32_t lx_flags, Handle& h, Attr& a) {
    int r = ensure_session();
    if (r) return r;
    if (path.empty()) return -lx::EXIST;
    uint64_t pid;
    Attr pa;
    const std::string parent = parent_of(path), name = leaf_of(path);
    r = resolve(parent, pid, &pa);
    if (r) return r;
    CreateIn ci{};
    ci.flags = (lx_flags & ~LX_O_TRUNC) | LX_O_CREAT | LX_O_EXCL;
    ci.mode = mode;
    std::vector<uint8_t> o;
    r = simple(CREATE, pid, &ci, sizeof ci, name.c_str(), name.size() + 1, &o);
    if (r) return r;
    if (o.size() < sizeof(EntryOut) + sizeof(OpenOut)) return -lx::IO;
    EntryOut e;
    OpenOut oo;
    std::memcpy(&e, o.data(), sizeof e);
    std::memcpy(&oo, o.data() + sizeof e, sizeof oo);
    a = attr_from(e.attr, nullptr);
    a.crtime_ns = a.mtime_ns;
    h = Handle{};
    h.nodeid = e.nodeid; h.fh = oo.fh; h.path = path; h.session = session_; h.flags = lx_flags & ~(LX_O_CREAT | LX_O_EXCL | LX_O_TRUNC);
    std::lock_guard<std::mutex> g(mu_);
    note_ref(path, e.nodeid, a, ttl_from(e.attr_valid, e.attr_valid_nsec));
    auto d = dirs_.find(fold_key_utf8(parent));
    if (d != dirs_.end()) { d->second.entries.push_back(Entry{name, a}); d->second.index.clear(); }
    return 0;
}

int FuseClient::mkdir(const std::string& path, uint32_t mode, Attr& a) {
    int r = ensure_session();
    if (r) return r;
    if (path.empty()) return -lx::EXIST;
    uint64_t pid;
    Attr pa;
    const std::string parent = parent_of(path), name = leaf_of(path);
    r = resolve(parent, pid, &pa);
    if (r) return r;
    MkdirIn mi{mode, 0};
    std::vector<uint8_t> o;
    r = simple(MKDIR, pid, &mi, sizeof mi, name.c_str(), name.size() + 1, &o);
    if (r) return r;
    if (o.size() < sizeof(EntryOut)) return -lx::IO;
    EntryOut e;
    std::memcpy(&e, o.data(), sizeof e);
    a = attr_from(e.attr, nullptr);
    a.crtime_ns = a.mtime_ns;
    std::lock_guard<std::mutex> g(mu_);
    note_ref(path, e.nodeid, a, ttl_from(e.attr_valid, e.attr_valid_nsec));
    auto d = dirs_.find(fold_key_utf8(parent));
    if (d != dirs_.end()) { d->second.entries.push_back(Entry{name, a}); d->second.index.clear(); }
    dirs_[fold_key_utf8(path)] = Dir{{}, now() + o_.attr_ttl_ms, {}};   // a new directory is empty
    return 0;
}

// ---- data ----------------------------------------------------------------------------------------------------------
int FuseClient::read(Handle& h, uint64_t off, uint8_t* dst, uint32_t len, uint32_t& got) {
    got = 0;
    int r = reopen(h);
    if (r) return r;
    if (h.dir || !h.fh) return -lx::ISDIR;
    while (got < len) {
        const uint32_t want = std::min<uint32_t>(len - got, o_.max_io);
        const uint64_t u = next_unique();
        uint32_t n = 0;
        r = t_.call(
            [&](uint8_t* req, size_t cap) -> size_t {
                ReadIn ri{};
                ri.fh = h.fh; ri.offset = off + got; ri.size = want;
                const size_t total = sizeof(InHeader) + sizeof ri;
                if (cap < total) return 0;
                std::memcpy(req + sizeof(InHeader), &ri, sizeof ri);
                return put_hdr(req, total, READ, u, h.nodeid);
            },
            sizeof(OutHeader) + want,
            [&](const uint8_t* rsp, size_t rl) -> int {
                const uint8_t* p; size_t pl;
                int e = reply_payload(rsp, rl, p, pl);
                if (e) return e;
                if (pl > want) pl = want;
                std::memcpy(dst + got, p, pl);
                n = static_cast<uint32_t>(pl);
                return 0;
            },
            o_.timeout_ms);
        if (r) return got ? 0 : r;
        got += n;
        if (n < want) break;   // end of file
    }
    return 0;
}

int FuseClient::write(Handle& h, uint64_t off, const uint8_t* src, uint32_t len, uint32_t& put) {
    put = 0;
    int r = reopen(h);
    if (r) return r;
    if (h.dir || !h.fh) return -lx::ISDIR;
    while (put < len) {
        const uint32_t chunk = std::min<uint32_t>(len - put, o_.max_io);
        const uint64_t u = next_unique();
        uint32_t n = 0;
        r = t_.call(
            [&](uint8_t* req, size_t cap) -> size_t {
                WriteIn wi{};
                wi.fh = h.fh; wi.offset = off + put; wi.size = chunk;
                const size_t total = sizeof(InHeader) + sizeof wi + chunk;
                if (cap < total) return 0;
                std::memcpy(req + sizeof(InHeader), &wi, sizeof wi);
                std::memcpy(req + sizeof(InHeader) + sizeof wi, src + put, chunk);
                return put_hdr(req, total, WRITE, u, h.nodeid);
            },
            4096,
            [&](const uint8_t* rsp, size_t rl) -> int {
                const uint8_t* p; size_t pl;
                int e = reply_payload(rsp, rl, p, pl);
                if (e) return e;
                if (pl < sizeof(WriteOut)) return -lx::IO;
                WriteOut wo;
                std::memcpy(&wo, p, sizeof wo);
                n = std::min(wo.size, chunk);
                return 0;
            },
            o_.timeout_ms);
        if (r) { if (put) break; return r; }
        put += n;
        if (n < chunk) break;
    }
    // keep the cached size/mtime current so WinFsp's GetFileInfo after a write needs no round trip
    std::lock_guard<std::mutex> g(mu_);
    auto it = nodes_.find(fold_key_utf8(h.path));
    if (it != nodes_.end()) {
        if (off + put > it->second.attr.size) it->second.attr.size = off + put;
        const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        it->second.attr.mtime_ns = it->second.attr.ctime_ns = static_cast<int64_t>(wall);
    }
    dirs_.erase(fold_key_utf8(parent_of(h.path)));
    return 0;
}

int FuseClient::setattr(const std::string& path, Handle* h, const SetAttr& s, Attr& out) {
    int r = ensure_session();
    if (r) return r;
    uint64_t id;
    if (h && h->nodeid && h->session == session_) id = h->nodeid;
    else { Attr a; r = resolve(path, id, &a); if (r) return r; }
    SetattrIn si{};
    if (s.set_mode) { si.valid |= FATTR_MODE; si.mode = s.mode; }
    if (s.set_size) { si.valid |= FATTR_SIZE; si.size = s.size; }
    if (s.set_atime) { si.valid |= FATTR_ATIME; si.atime = static_cast<uint64_t>(s.atime_ns / 1000000000LL); si.atimensec = static_cast<uint32_t>(s.atime_ns % 1000000000LL); }
    if (s.set_mtime) { si.valid |= FATTR_MTIME; si.mtime = static_cast<uint64_t>(s.mtime_ns / 1000000000LL); si.mtimensec = static_cast<uint32_t>(s.mtime_ns % 1000000000LL); }
    if (wsm_ext_ && s.set_crtime) { si.valid |= WSMFS_REV_FATTR_CRTIME; si.ctime = static_cast<uint64_t>(s.crtime_ns / 1000000000LL); si.ctimensec = static_cast<uint32_t>(s.crtime_ns % 1000000000LL); }
    if (wsm_ext_ && s.set_hidden) { si.valid |= WSMFS_REV_FATTR_FLAGS; si.unused4 = s.hidden ? 0x8000u : 0; }
    if (h && h->fh && !h->dir && h->session == session_) { si.valid |= FATTR_FH; si.fh = h->fh; }
    if (!si.valid) return stat(path, out);
    std::vector<uint8_t> o;
    r = simple(SETATTR, id, &si, sizeof si, nullptr, 0, &o);
    if (r) return r;
    if (o.size() < sizeof(AttrOut)) return -lx::IO;
    AttrOut ao;
    std::memcpy(&ao, o.data(), sizeof ao);
    out = attr_from(ao.attr, nullptr);
    std::lock_guard<std::mutex> g(mu_);
    auto it = nodes_.find(fold_key_utf8(path));
    if (it != nodes_.end()) {
        out.crtime_ns = s.set_crtime ? s.crtime_ns : it->second.attr.crtime_ns;
        out.bsd_flags = s.set_hidden ? ((it->second.attr.bsd_flags & ~0x8000u) | (s.hidden ? 0x8000u : 0)) : it->second.attr.bsd_flags;
        it->second.attr = out;
        it->second.attr_exp = now() + ttl_from(ao.attr_valid, ao.attr_valid_nsec);
    }
    dirs_.erase(fold_key_utf8(parent_of(path)));
    return 0;
}

int FuseClient::fsync(Handle& h) {
    int r = reopen(h);
    if (r) return r;
    if (!h.fh) return 0;
    FsyncIn fi{};
    fi.fh = h.fh;
    return simple(h.dir ? FSYNCDIR : FSYNC, h.nodeid, &fi, sizeof fi, nullptr, 0, nullptr);
}

int FuseClient::release(Handle& h) {
    int r = 0;
    if (h.fh && h.session == session_ && h.session == t_.session()) {
        ReleaseIn ri{};
        ri.fh = h.fh;
        r = simple(h.dir ? RELEASEDIR : RELEASE, h.nodeid, &ri, sizeof ri, nullptr, 0, nullptr);
    }
    if (!h.dir) {
        // what the Mac stored (mtime with its own clock, final size) is fetched fresh next time
        std::lock_guard<std::mutex> g(mu_);
        auto it = nodes_.find(fold_key_utf8(h.path));
        if (it != nodes_.end() && (h.flags & 3u) != 0) it->second.attr_exp = 0;
    }
    h.fh = 0;
    flush_forgets();
    return r == -lx::NOTCONN ? 0 : r;
}

// ---- namespace changes ---------------------------------------------------------------------------------------------
int FuseClient::unlink(const std::string& path) {
    int r = ensure_session();
    if (r) return r;
    if (path.empty()) return -lx::PERM;
    uint64_t pid;
    Attr pa;
    const std::string parent = parent_of(path), name = leaf_of(path);
    r = resolve(parent, pid, &pa);
    if (r) return r;
    r = simple(UNLINK, pid, name.c_str(), name.size() + 1, nullptr, 0, nullptr);
    std::lock_guard<std::mutex> g(mu_);
    drop_locked(fold_key_utf8(path), false);
    auto d = dirs_.find(fold_key_utf8(parent));
    if (d != dirs_.end()) {
        if (r == 0) {
            const std::string k = fold_key_utf8(name);
            auto& v = d->second.entries;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Entry& e) { return fold_key_utf8(e.name) == k; }), v.end());
            d->second.index.clear();
        } else {
            dirs_.erase(d);
        }
    }
    if (r == 0) note_negative(path);
    return r;
}

int FuseClient::rmdir(const std::string& path) {
    int r = ensure_session();
    if (r) return r;
    if (path.empty()) return -lx::PERM;
    uint64_t pid;
    Attr pa;
    const std::string parent = parent_of(path), name = leaf_of(path);
    r = resolve(parent, pid, &pa);
    if (r) return r;
    r = simple(RMDIR, pid, name.c_str(), name.size() + 1, nullptr, 0, nullptr);
    std::lock_guard<std::mutex> g(mu_);
    drop_locked(fold_key_utf8(path), true);
    dirs_.erase(fold_key_utf8(parent));
    if (r == 0) note_negative(path);
    return r;
}

int FuseClient::rename(const std::string& from, const std::string& to, bool replace) {
    int r = ensure_session();
    if (r) return r;
    if (from.empty() || to.empty()) return -lx::PERM;
    uint64_t pf, pt;
    Attr a;
    r = resolve(parent_of(from), pf, &a);
    if (r) return r;
    r = resolve(parent_of(to), pt, &a);
    if (r) return r;
    const std::string nf = leaf_of(from), nt = leaf_of(to);
    std::string names = nf;
    names.push_back('\0');
    names += nt;
    names.push_back('\0');
    Rename2In ri{};
    ri.newdir = pt;
    ri.flags = replace ? 0 : kRenameNoReplace;
    r = simple(RENAME2, pf, &ri, sizeof ri, names.data(), names.size(), nullptr);
    if ((r == -lx::NOSYS || r == -lx::INVAL) && !replace) {
        // a server without RENAME2 flags: check the target ourselves, then a plain rename
        Attr ta;
        int s = stat(to, ta);
        if (s == 0 && fold_key_utf8(from) != fold_key_utf8(to)) return -lx::EXIST;
        RenameIn r1{pt};
        r = simple(RENAME, pf, &r1, sizeof r1, names.data(), names.size(), nullptr);
    } else if (r == -lx::NOSYS || r == -lx::INVAL) {
        RenameIn r1{pt};
        r = simple(RENAME, pf, &r1, sizeof r1, names.data(), names.size(), nullptr);
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        drop_locked(fold_key_utf8(from), true);
        drop_locked(fold_key_utf8(to), true);
        dirs_.erase(fold_key_utf8(parent_of(from)));
        dirs_.erase(fold_key_utf8(parent_of(to)));
    }
    flush_forgets();
    return r;
}

int FuseClient::readlink(const std::string& path, std::string& target) {
    int r = ensure_session();
    if (r) return r;
    uint64_t id;
    Attr a;
    r = resolve(path, id, &a);
    if (r) return r;
    std::vector<uint8_t> o;
    r = simple(READLINK, id, nullptr, 0, nullptr, 0, &o, 8192);
    if (r) return r;
    target.assign(o.begin(), o.end());
    return 0;
}

int FuseClient::symlink(const std::string& path, const std::string& target, Attr& a) {
    int r = ensure_session();
    if (r) return r;
    uint64_t pid;
    Attr pa;
    const std::string parent = parent_of(path), name = leaf_of(path);
    r = resolve(parent, pid, &pa);
    if (r) return r;
    std::string args = name;
    args.push_back('\0');
    args += target;
    args.push_back('\0');
    std::vector<uint8_t> o;
    r = simple(SYMLINK, pid, args.data(), args.size(), nullptr, 0, &o);
    if (r) return r;
    if (o.size() < sizeof(EntryOut)) return -lx::IO;
    EntryOut e;
    std::memcpy(&e, o.data(), sizeof e);
    a = attr_from(e.attr, nullptr);
    std::lock_guard<std::mutex> g(mu_);
    note_ref(path, e.nodeid, a, ttl_from(e.attr_valid, e.attr_valid_nsec));
    dirs_.erase(fold_key_utf8(parent));
    return 0;
}

int FuseClient::statfs(Statfs& out) {
    int r = ensure_session();
    if (r) return r;
    std::vector<uint8_t> o;
    r = simple(STATFS, FUSE_ROOT_ID, nullptr, 0, nullptr, 0, &o);
    if (r) return r;
    if (o.size() < sizeof(Kstatfs)) return -lx::IO;
    Kstatfs k;
    std::memcpy(&k, o.data(), sizeof k);
    out.blocks = k.blocks; out.bfree = k.bfree; out.bavail = k.bavail; out.files = k.files; out.ffree = k.ffree;
    out.bsize = k.bsize ? k.bsize : 4096; out.frsize = k.frsize ? k.frsize : out.bsize; out.namelen = k.namelen;
    return 0;
}

}  // namespace wsm::macfs
