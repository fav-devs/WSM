#pragma once
// FuseClient: a path-based FUSE client for a Windows file system (WinFsp is path-based; FUSE is nodeid-based). It keeps
// a case-insensitive cache of paths -> (nodeid, attributes) and of directory listings, counts lookup references and
// sends them back with BATCH_FORGET, and uses the WSM opcodes (LOOKUP_PATH, READDIRX, GETATTRX) when the server offers
// them (the Mac daemon), falling back to plain FUSE otherwise (the Windows FuseServer, for the loopback experiment).
// Portable C++20; paths are Mac client paths in UTF-8 ("Home/Documents/a.txt", "" = the root).
#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace wsm::macfs {

class RevClient;

// One request/reply exchange. build() writes the request into req (cap bytes) and returns its length (0 = failed);
// parse() reads the reply in place. Returns a negative errno for transport failures (-ENOTCONN, -ETIMEDOUT, -ESTALE,
// -EIO), otherwise parse()'s return value.
struct Transport {
    virtual ~Transport() = default;
    virtual int call(const std::function<size_t(uint8_t* req, size_t cap)>& build, size_t rsp_cap,
                     const std::function<int(const uint8_t* rsp, size_t len)>& parse, uint32_t timeout_ms) = 0;
    virtual uint64_t session() const = 0;      // changes when the server lost all state (nodeids, handles)
};

// Transport over the shared-memory reverse channel.
class RevTransport : public Transport {
public:
    explicit RevTransport(RevClient& c) : c_(c) {}
    int call(const std::function<size_t(uint8_t*, size_t)>& build, size_t rsp_cap,
             const std::function<int(const uint8_t*, size_t)>& parse, uint32_t timeout_ms) override;
    uint64_t session() const override;
private:
    RevClient& c_;
};

// Transport that calls a FUSE handler directly (tests; loopback without a ring).
class DirectTransport : public Transport {
public:
    using Handler = std::function<size_t(const uint8_t* req, size_t len, uint8_t* rsp, size_t cap)>;
    explicit DirectTransport(Handler h) : h_(std::move(h)), req_(1u << 21), rsp_(1u << 21) {}
    int call(const std::function<size_t(uint8_t*, size_t)>& build, size_t rsp_cap,
             const std::function<int(const uint8_t*, size_t)>& parse, uint32_t timeout_ms) override;
    uint64_t session() const override { return session_; }
    void bump_session() { ++session_; }
private:
    Handler h_;
    std::mutex mu_;
    std::vector<uint8_t> req_, rsp_;
    uint64_t session_ = 1;
};

struct Attr {
    uint64_t ino = 0, size = 0, blocks = 0;
    int64_t atime_ns = 0, mtime_ns = 0, ctime_ns = 0, crtime_ns = 0;
    uint32_t mode = 0, nlink = 0, uid = 0, gid = 0, bsd_flags = 0, af = 0;
    bool is_dir() const { return (mode & 0170000u) == 0040000u; }
    bool is_link() const { return (mode & 0170000u) == 0120000u; }
    bool is_reg() const { return (mode & 0170000u) == 0100000u; }
    bool nowrite() const;
    bool hidden_flag() const { return (bsd_flags & 0x8000u) != 0; }   // UF_HIDDEN
};

struct Entry {
    std::string name;      // Mac name (UTF-8)
    Attr attr;
};

struct Statfs { uint64_t blocks = 0, bfree = 0, bavail = 0, files = 0, ffree = 0; uint32_t bsize = 4096, frsize = 4096, namelen = 255; };

struct Handle {
    uint64_t nodeid = 0, fh = 0, session = 0;
    bool dir = false;
    uint32_t flags = 0;    // Linux open flags used
    std::string path;
};

struct SetAttr {
    bool set_mode = false, set_size = false, set_atime = false, set_mtime = false, set_crtime = false, set_hidden = false;
    uint32_t mode = 0;
    uint64_t size = 0;
    int64_t atime_ns = 0, mtime_ns = 0, crtime_ns = 0;
    bool hidden = false;
};

struct ClientOptions {
    uint32_t timeout_ms = 30000;          // per request
    uint32_t attr_ttl_ms = 60000;         // with the Mac's change feed; capped by the server's own validity otherwise
    uint32_t neg_ttl_ms = 1000;           // "does not exist" answers
    bool use_server_ttl = false;          // true when there is no change feed (loopback): honour the server's entry_valid
    bool hide_mac_metadata = true;        // .DS_Store, ._*, .Spotlight-V100, ...
    size_t max_nodes = 100000;            // referenced nodes kept before the oldest are forgotten
    uint32_t max_io = 1024 * 1024;        // bytes per READ / WRITE request
};

struct ClientStats { uint64_t requests = 0, attr_hits = 0, list_hits = 0, lookups = 0, forgets = 0, invalidations = 0, reopens = 0; };

class FuseClient {
public:
    using Clock = std::function<uint64_t()>;   // ms, monotonic
    FuseClient(Transport& t, ClientOptions o = {}, Clock clock = {});
    ~FuseClient();

    int connect();                                  // FUSE_INIT (done again automatically after a session change)
    bool wsm_ext() const { return wsm_ext_; }

    int stat(const std::string& path, Attr& out);
    int list(const std::string& path, std::vector<Entry>& out);    // without "." and ".."; hidden metadata removed
    int open(const std::string& path, uint32_t lx_flags, Handle& h, Attr& a);   // file or directory
    int create(const std::string& path, uint32_t mode, uint32_t lx_flags, Handle& h, Attr& a);   // exclusive create
    int mkdir(const std::string& path, uint32_t mode, Attr& a);
    int read(Handle& h, uint64_t off, uint8_t* dst, uint32_t len, uint32_t& got);
    int write(Handle& h, uint64_t off, const uint8_t* src, uint32_t len, uint32_t& put);
    int setattr(const std::string& path, Handle* h, const SetAttr& s, Attr& out);
    int fsync(Handle& h);
    int release(Handle& h);
    int unlink(const std::string& path);
    int rmdir(const std::string& path);
    int rename(const std::string& from, const std::string& to, bool replace);
    int readlink(const std::string& path, std::string& target);
    int symlink(const std::string& path, const std::string& target, Attr& a);
    int statfs(Statfs& out);

    // The Mac's spelling of name inside dir, from a cached listing only (no request). For WinFsp's name
    // normalization: Windows shows "Documents" even if the user typed "documents". false: not known (not cached).
    bool real_name(const std::string& dir, const std::string& name, std::string& out);

    // Change feed and housekeeping
    void invalidate(const std::string& path, bool subtree);   // something changed at path (or below it)
    void invalidate_all();
    void flush_forgets();                                     // send queued BATCH_FORGET now
    size_t node_count() const;
    uint64_t outstanding_lookups() const;                     // sum of lookup references the server holds for us
    ClientStats stats() const;

private:
    struct Node {
        std::string path;             // as first seen (case preserved)
        uint64_t nodeid = 0;          // 0: not referenced (attributes only, e.g. from a listing)
        uint64_t nlookup = 0;
        Attr attr;
        uint64_t attr_exp = 0;        // ms; 0 = no valid attributes
        bool negative = false;        // "does not exist" until attr_exp
        std::list<std::string>::iterator lru;
        bool in_lru = false;
    };
    struct Dir {
        std::vector<Entry> entries;
        uint64_t exp = 0;
        std::unordered_map<std::string, uint32_t> index;   // folded name -> entry (built on first real_name())
    };

    uint64_t now() const { return clock_ ? clock_() : steady_ms(); }
    static uint64_t steady_ms();
    uint64_t next_unique() { return ++unique_; }
    int ensure_session();
    int do_init();
    int resolve(const std::string& path, uint64_t& nodeid, Attr* attr);       // referenced nodeid for path
    int lookup_remote(const std::string& path, uint64_t& nodeid, Attr& attr);
    int getattr_remote(uint64_t nodeid, const Handle* h, Attr& attr, uint64_t& ttl);
    int fetch_listing(const std::string& path, std::vector<Entry>& out);
    static const Entry* find_entry_locked(Dir& d, const std::string& name);   // via the folded-name index
    void note_attr(const std::string& path, const Attr& a, uint64_t ttl_ms);  // lock held
    void note_ref(const std::string& path, uint64_t nodeid, const Attr& a, uint64_t ttl_ms);   // lock held
    void note_negative(const std::string& path);                               // lock held
    void drop_locked(const std::string& key, bool subtree);
    void evict_locked();
    void reset_state_locked();
    void queue_forget_locked(uint64_t nodeid, uint64_t n);
    uint64_t ttl_from(uint64_t valid_s, uint32_t valid_ns) const;
    int reopen(Handle& h);
    int simple(uint32_t opcode, uint64_t nodeid, const void* arg, size_t alen, const void* arg2, size_t alen2,
               std::vector<uint8_t>* out, size_t rsp_cap = 4096);

    Transport& t_;
    ClientOptions o_;
    Clock clock_;
    std::atomic<uint64_t> unique_{0};
    bool wsm_ext_ = false;
    uint64_t session_ = 0;
    bool inited_ = false;

    mutable std::mutex mu_;
    std::unordered_map<std::string, Node> nodes_;         // key: folded path
    std::unordered_map<std::string, Dir> dirs_;           // key: folded path
    std::list<std::string> lru_;                          // keys of referenced nodes, most recent at the front
    std::vector<std::pair<uint64_t, uint64_t>> forgets_;
    ClientStats st_;
};

// Helpers shared with the WinFsp layer
std::string parent_of(const std::string& path);   // "a/b/c" -> "a/b", "a" -> ""
std::string leaf_of(const std::string& path);     // "a/b/c" -> "c"
std::string join_path(const std::string& dir, const std::string& name);

}  // namespace wsm::macfs
