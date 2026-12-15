// Minimal SFTP protocol version 3 client (draft-ietf-secsh-filexfer-02) as spoken by OpenSSH's
// sftp-server. Portable: it only needs a byte-stream Transport, so it is unit-tested against an
// in-process fake server. Thread-safe: requests from many threads are multiplexed by request id.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsmfs {

enum PacketType : uint8_t {
    FXP_INIT = 1, FXP_VERSION = 2, FXP_OPEN = 3, FXP_CLOSE = 4, FXP_READ = 5, FXP_WRITE = 6,
    FXP_LSTAT = 7, FXP_FSTAT = 8, FXP_SETSTAT = 9, FXP_FSETSTAT = 10, FXP_OPENDIR = 11,
    FXP_READDIR = 12, FXP_REMOVE = 13, FXP_MKDIR = 14, FXP_RMDIR = 15, FXP_REALPATH = 16,
    FXP_STAT = 17, FXP_RENAME = 18, FXP_READLINK = 19, FXP_SYMLINK = 20,
    FXP_STATUS = 101, FXP_HANDLE = 102, FXP_DATA = 103, FXP_NAME = 104, FXP_ATTRS = 105,
    FXP_EXTENDED = 200, FXP_EXTENDED_REPLY = 201,
};
enum OpenFlags : uint32_t { OPEN_READ = 1, OPEN_WRITE = 2, OPEN_APPEND = 4, OPEN_CREAT = 8, OPEN_TRUNC = 16, OPEN_EXCL = 32 };
enum AttrFlags : uint32_t { ATTR_SIZE = 1, ATTR_UIDGID = 2, ATTR_PERMISSIONS = 4, ATTR_ACMODTIME = 8, ATTR_EXTENDED = 0x80000000u };
enum : uint32_t { S_FMT = 0170000, S_DIR = 0040000, S_REG = 0100000, S_LNK = 0120000 };

// Status codes: 0..8 are the protocol's; >=100 are local failures.
enum Code : int {
    OK = 0, END_OF_FILE = 1, NO_SUCH_FILE = 2, PERMISSION_DENIED = 3, FAILURE = 4, BAD_MESSAGE = 5,
    NO_CONNECTION = 6, CONNECTION_LOST = 7, OP_UNSUPPORTED = 8,
    TIMEOUT = 100, PROTOCOL_ERROR = 101, CANCELLED = 102, TOO_LARGE = 103,
};
inline bool is_connection_error(int c) { return c == NO_CONNECTION || c == CONNECTION_LOST || c == TIMEOUT || c == PROTOCOL_ERROR; }
const char* code_name(int c);

constexpr uint32_t kMaxPacket = 1u << 20;      // we never accept a packet larger than this
constexpr uint32_t kReadChunk = 64 * 1024;     // OpenSSH sftp-server caps a READ reply at 64 KiB
constexpr uint32_t kWriteChunk = 32 * 1024;
constexpr size_t kMaxDirEntries = 200000;      // resource cap per directory listing
constexpr size_t kMaxNameLen = 4096;

// ---- wire codec ------------------------------------------------------------------------------
class Writer {
public:
    Writer& u8(uint8_t v) { b_.push_back(v); return *this; }
    Writer& u32(uint32_t v) { for (int i = 3; i >= 0; --i) b_.push_back(uint8_t(v >> (8 * i))); return *this; }
    Writer& u64(uint64_t v) { for (int i = 7; i >= 0; --i) b_.push_back(uint8_t(v >> (8 * i))); return *this; }
    Writer& str(const std::string& s) { u32(uint32_t(s.size())); b_.insert(b_.end(), s.begin(), s.end()); return *this; }
    Writer& raw(const void* p, size_t n) { auto* c = static_cast<const uint8_t*>(p); b_.insert(b_.end(), c, c + n); return *this; }
    const std::vector<uint8_t>& bytes() const { return b_; }
    std::vector<uint8_t>& bytes() { return b_; }
private:
    std::vector<uint8_t> b_;
};
class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    explicit Reader(const std::vector<uint8_t>& v) : p_(v.data()), n_(v.size()) {}
    uint8_t u8() { if (!need(1)) return 0; uint8_t v = *p_; ++p_; --n_; return v; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v = 0; for (int i = 0; i < 4; ++i) v = (v << 8) | p_[i]; p_ += 4; n_ -= 4; return v; }
    uint64_t u64() { uint64_t hi = u32(), lo = u32(); return (hi << 32) | lo; }
    std::string str(size_t max = kMaxPacket) {
        uint32_t len = u32();
        if (!ok_ || len > max || !need(len)) { ok_ = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p_), len); p_ += len; n_ -= len; return s;
    }
    bool ok() const { return ok_; }
    size_t remaining() const { return n_; }
    const uint8_t* ptr() const { return p_; }
private:
    bool need(size_t n) { if (!ok_ || n_ < n) { ok_ = false; return false; } return true; }
    const uint8_t* p_; size_t n_; bool ok_ = true;
};

struct Attrs {
    uint32_t flags = 0;
    uint64_t size = 0;
    uint32_t uid = 0, gid = 0, perm = 0, atime = 0, mtime = 0;
    bool has_size() const { return flags & ATTR_SIZE; }
    bool has_perm() const { return flags & ATTR_PERMISSIONS; }
    bool has_time() const { return flags & ATTR_ACMODTIME; }
    bool is_dir() const { return has_perm() && (perm & S_FMT) == S_DIR; }
    bool is_reg() const { return has_perm() && (perm & S_FMT) == S_REG; }
    bool is_link() const { return has_perm() && (perm & S_FMT) == S_LNK; }
};
void encode_attrs(Writer& w, const Attrs& a);
bool decode_attrs(Reader& r, Attrs& a);

struct DirEntry { std::string name; std::string longname; Attrs attrs; };

// ---- transport -------------------------------------------------------------------------------
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool write(const void* data, size_t n) = 0;      // false on failure
    virtual size_t read(void* data, size_t max) = 0;         // blocks; 0 on EOF/failure
    virtual void shutdown() = 0;                             // unblocks read(); idempotent
    virtual std::string diagnostics() { return {}; }
};

struct Response { uint8_t type = 0; std::vector<uint8_t> body; };   // body excludes type and id

struct ClientOptions {
    int request_timeout_ms = 5000;
    int data_timeout_ms = 15000;
    int window = 48;                 // outstanding READ/WRITE requests per transfer
};

class Client {
public:
    explicit Client(std::unique_ptr<Transport> t, ClientOptions o = {});
    ~Client();
    Client(const Client&) = delete; Client& operator=(const Client&) = delete;

    int handshake();                              // INIT/VERSION
    bool alive() const { return !dead_.load(); }
    int version() const { return version_; }
    bool has_extension(const std::string& n) const { return extensions_.count(n) != 0; }
    void close_connection();                      // fail everything and stop
    std::string diagnostics() { return t_->diagnostics(); }

    int stat(const std::string& path, Attrs& out);
    int lstat(const std::string& path, Attrs& out);
    int fstat(const std::string& handle, Attrs& out);
    int setstat(const std::string& path, const Attrs& a);
    int fsetstat(const std::string& handle, const Attrs& a);
    int realpath(const std::string& path, std::string& out);
    int readlink(const std::string& path, std::string& out);
    int symlink(const std::string& target, const std::string& link_path);   // OpenSSH argument order
    int remove(const std::string& path);
    int mkdir(const std::string& path, uint32_t mode);
    int rmdir(const std::string& path);
    int rename(const std::string& from, const std::string& to, bool overwrite);

    int opendir(const std::string& path, std::string& handle);
    int readdir(const std::string& handle, std::vector<DirEntry>& out);      // OK, or END_OF_FILE when done
    int listdir(const std::string& path, std::vector<DirEntry>& out);        // all entries, without . and ..
    int open(const std::string& path, uint32_t flags, const Attrs& a, std::string& handle);
    int close(const std::string& handle);
    int read(const std::string& handle, uint64_t off, uint32_t len, std::string& out);
    int write(const std::string& handle, uint64_t off, const void* data, size_t n);

    // Pipelined ranged read. The sink receives data strictly in order; return false to cancel.
    int read_range(const std::string& handle, uint64_t off, uint64_t len,
                   const std::function<bool(uint64_t offset, const char* data, size_t n)>& sink);
    // Pipelined write of a buffer (split into kWriteChunk packets).
    int write_all(const std::string& handle, uint64_t off, const void* data, size_t n);

    // Low-level, exposed for tests.
    int call(uint8_t type, const Writer& body, Response& rsp, int timeout_ms = 0);

private:
    struct Slot { bool done = false; Response rsp; int err = 0; };
    int send(uint8_t type, const Writer& body, uint32_t& id);
    int wait(uint32_t id, Response& rsp, int timeout_ms);
    void reader_loop();
    void fail_all(int code);
    static int status_of(const Response& r, bool want_status);
    int simple(uint8_t type, const Writer& body);
    int attrs_call(uint8_t type, const Writer& body, Attrs& out);

    std::unique_ptr<Transport> t_;
    ClientOptions opt_;
    std::mutex wmu_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<uint32_t, std::shared_ptr<Slot>> pending_;
    uint32_t next_id_ = 1;
    std::atomic<bool> dead_{false};
    int dead_code_ = CONNECTION_LOST;
    int version_ = 0;
    std::map<std::string, std::string> extensions_;
    std::thread reader_;
};

// Lazily (re)connects with back-off so callers fail fast (no hangs) while the guest is down.
class Session {
public:
    using Factory = std::function<std::unique_ptr<Transport>()>;
    Session(Factory f, ClientOptions o = {}) : factory_(std::move(f)), opt_(o) {}
    // Returns a live client or null with err set (NO_CONNECTION while backing off).
    std::shared_ptr<Client> get(int& err);
    void drop(const std::shared_ptr<Client>& c);
    bool online() const { return online_.load(); }
    std::string last_error() const;
    void shutdown();
    // Run fn(Client&)->int on a live client; one transparent retry on a connection error if idempotent.
    int run(const std::function<int(Client&)>& fn, bool idempotent = true);
private:
    Factory factory_;
    ClientOptions opt_;
    mutable std::mutex mu_;
    std::shared_ptr<Client> client_;
    std::chrono::steady_clock::time_point next_attempt_{};
    int backoff_ms_ = 500;
    std::atomic<bool> online_{false};
    std::string last_error_;
    bool stopped_ = false;
};

}  // namespace wsmfs
