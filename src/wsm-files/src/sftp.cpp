#include "wsmfs/sftp.hpp"
#include <algorithm>
#include <deque>

namespace wsmfs {

const char* code_name(int c) {
    switch (c) {
    case OK: return "ok"; case END_OF_FILE: return "end of file"; case NO_SUCH_FILE: return "no such file";
    case PERMISSION_DENIED: return "permission denied"; case FAILURE: return "failure"; case BAD_MESSAGE: return "bad message";
    case NO_CONNECTION: return "no connection"; case CONNECTION_LOST: return "connection lost";
    case OP_UNSUPPORTED: return "unsupported"; case TIMEOUT: return "timeout"; case PROTOCOL_ERROR: return "protocol error";
    case CANCELLED: return "cancelled"; case TOO_LARGE: return "too large";
    }
    return "error";
}

void encode_attrs(Writer& w, const Attrs& a) {
    uint32_t f = a.flags & (ATTR_SIZE | ATTR_PERMISSIONS | ATTR_ACMODTIME | ATTR_UIDGID);
    w.u32(f);
    if (f & ATTR_SIZE) w.u64(a.size);
    if (f & ATTR_UIDGID) w.u32(a.uid).u32(a.gid);
    if (f & ATTR_PERMISSIONS) w.u32(a.perm);
    if (f & ATTR_ACMODTIME) w.u32(a.atime).u32(a.mtime);
}

bool decode_attrs(Reader& r, Attrs& a) {
    a = Attrs{};
    uint32_t f = r.u32();
    a.flags = f & ~ATTR_EXTENDED;
    if (f & ATTR_SIZE) a.size = r.u64();
    if (f & ATTR_UIDGID) { a.uid = r.u32(); a.gid = r.u32(); }
    if (f & ATTR_PERMISSIONS) a.perm = r.u32();
    if (f & ATTR_ACMODTIME) { a.atime = r.u32(); a.mtime = r.u32(); }
    if (f & ATTR_EXTENDED) {
        uint32_t n = r.u32();
        if (n > 1024) return false;
        for (uint32_t i = 0; i < n && r.ok(); ++i) { r.str(); r.str(); }
    }
    return r.ok();
}

Client::Client(std::unique_ptr<Transport> t, ClientOptions o) : t_(std::move(t)), opt_(o) {
    reader_ = std::thread([this] { reader_loop(); });
}
Client::~Client() { close_connection(); if (reader_.joinable()) reader_.join(); }

void Client::fail_all(int code) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!dead_.exchange(true)) dead_code_ = code;
    for (auto& [id, s] : pending_) if (!s->done) { s->done = true; s->err = dead_code_; }
    cv_.notify_all();
}
void Client::close_connection() { fail_all(CONNECTION_LOST); t_->shutdown(); }

static bool read_exact(Transport& t, uint8_t* p, size_t n) {
    while (n) { size_t g = t.read(p, n); if (!g) return false; p += g; n -= g; }
    return true;
}

void Client::reader_loop() {
    for (;;) {
        uint8_t hdr[4];
        if (!read_exact(*t_, hdr, 4)) break;
        uint32_t len = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | hdr[3];
        if (len < 1 || len > kMaxPacket) { fail_all(PROTOCOL_ERROR); t_->shutdown(); return; }
        std::vector<uint8_t> pkt(len);
        if (!read_exact(*t_, pkt.data(), len)) break;
        Reader r(pkt);
        uint8_t type = r.u8();
        uint32_t id = 0;
        if (type != FXP_VERSION) id = r.u32();
        if (!r.ok()) { fail_all(PROTOCOL_ERROR); t_->shutdown(); return; }
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pending_.find(id);
        if (it == pending_.end() || it->second->done) continue;     // unsolicited or late reply: ignore
        it->second->rsp.type = type;
        size_t off = type == FXP_VERSION ? 1 : 5;
        it->second->rsp.body.assign(pkt.begin() + off, pkt.end());
        it->second->done = true;
        cv_.notify_all();
    }
    fail_all(CONNECTION_LOST);
}

int Client::send(uint8_t type, const Writer& body, uint32_t& id) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (dead_) return dead_code_;
        id = next_id_++;
        if (next_id_ == 0) next_id_ = 1;
        pending_[id] = std::make_shared<Slot>();
    }
    Writer pkt;
    pkt.u32(uint32_t(body.bytes().size() + 5)).u8(type).u32(id).raw(body.bytes().data(), body.bytes().size());
    bool ok;
    { std::lock_guard<std::mutex> lk(wmu_); ok = t_->write(pkt.bytes().data(), pkt.bytes().size()); }
    if (!ok) { fail_all(CONNECTION_LOST); t_->shutdown(); return CONNECTION_LOST; }
    return OK;
}

int Client::wait(uint32_t id, Response& rsp, int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    auto it = pending_.find(id);
    if (it == pending_.end()) return PROTOCOL_ERROR;
    auto slot = it->second;
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return slot->done; })) {
        pending_.erase(id);
        lk.unlock();
        fail_all(TIMEOUT);          // a hung stream cannot be trusted any more: drop and reconnect
        t_->shutdown();
        return TIMEOUT;
    }
    pending_.erase(id);
    if (slot->err) return slot->err;
    rsp = std::move(slot->rsp);
    return OK;
}

int Client::call(uint8_t type, const Writer& body, Response& rsp, int timeout_ms) {
    uint32_t id;
    if (int e = send(type, body, id)) return e;
    return wait(id, rsp, timeout_ms ? timeout_ms : opt_.request_timeout_ms);
}

int Client::status_of(const Response& r, bool) {
    if (r.type != FXP_STATUS) return PROTOCOL_ERROR;
    Reader rd(r.body);
    uint32_t c = rd.u32();
    return rd.ok() ? int(c) : PROTOCOL_ERROR;
}

int Client::simple(uint8_t type, const Writer& body) {
    Response r;
    if (int e = call(type, body, r)) return e;
    return status_of(r, true);
}

int Client::attrs_call(uint8_t type, const Writer& body, Attrs& out) {
    Response r;
    if (int e = call(type, body, r)) return e;
    if (r.type == FXP_STATUS) return status_of(r, true) ? status_of(r, true) : PROTOCOL_ERROR;
    if (r.type != FXP_ATTRS) return PROTOCOL_ERROR;
    Reader rd(r.body);
    return decode_attrs(rd, out) ? OK : PROTOCOL_ERROR;
}

int Client::handshake() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_[0] = std::make_shared<Slot>();
    }
    Writer w;
    w.u32(5).u8(FXP_INIT).u32(3);
    { std::lock_guard<std::mutex> lk(wmu_); if (!t_->write(w.bytes().data(), w.bytes().size())) { fail_all(CONNECTION_LOST); return CONNECTION_LOST; } }
    Response r;
    if (int e = wait(0, r, opt_.request_timeout_ms)) return e;
    if (r.type != FXP_VERSION) return PROTOCOL_ERROR;
    Reader rd(r.body);
    version_ = int(rd.u32());
    while (rd.remaining() && rd.ok()) { std::string n = rd.str(256), d = rd.str(1024); if (rd.ok()) extensions_[n] = d; }
    if (version_ < 3) return PROTOCOL_ERROR;
    return OK;
}

int Client::stat(const std::string& p, Attrs& o) { Writer w; w.str(p); return attrs_call(FXP_STAT, w, o); }
int Client::lstat(const std::string& p, Attrs& o) { Writer w; w.str(p); return attrs_call(FXP_LSTAT, w, o); }
int Client::fstat(const std::string& h, Attrs& o) { Writer w; w.str(h); return attrs_call(FXP_FSTAT, w, o); }
int Client::setstat(const std::string& p, const Attrs& a) { Writer w; w.str(p); encode_attrs(w, a); return simple(FXP_SETSTAT, w); }
int Client::fsetstat(const std::string& h, const Attrs& a) { Writer w; w.str(h); encode_attrs(w, a); return simple(FXP_FSETSTAT, w); }
int Client::remove(const std::string& p) { Writer w; w.str(p); return simple(FXP_REMOVE, w); }
int Client::mkdir(const std::string& p, uint32_t mode) {
    Writer w; w.str(p); Attrs a; a.flags = ATTR_PERMISSIONS; a.perm = mode; encode_attrs(w, a); return simple(FXP_MKDIR, w);
}
int Client::rmdir(const std::string& p) { Writer w; w.str(p); return simple(FXP_RMDIR, w); }
int Client::symlink(const std::string& target, const std::string& link_path) {
    Writer w; w.str(target).str(link_path); return simple(FXP_SYMLINK, w);   // OpenSSH: target first
}
int Client::rename(const std::string& from, const std::string& to, bool overwrite) {
    Writer w;
    if (overwrite && has_extension("posix-rename@openssh.com")) {
        w.str("posix-rename@openssh.com").str(from).str(to);
        return simple(FXP_EXTENDED, w);
    }
    w.str(from).str(to);
    return simple(FXP_RENAME, w);
}

static int name_reply(const Response& r, std::string& out) {
    if (r.type == FXP_STATUS) { Reader rd(r.body); uint32_t c = rd.u32(); return rd.ok() && c ? int(c) : PROTOCOL_ERROR; }
    if (r.type != FXP_NAME) return PROTOCOL_ERROR;
    Reader rd(r.body);
    if (rd.u32() < 1) return PROTOCOL_ERROR;
    out = rd.str(kMaxNameLen);
    return rd.ok() ? OK : PROTOCOL_ERROR;
}
int Client::realpath(const std::string& p, std::string& out) {
    Writer w; w.str(p); Response r; if (int e = call(FXP_REALPATH, w, r)) return e; return name_reply(r, out);
}
int Client::readlink(const std::string& p, std::string& out) {
    Writer w; w.str(p); Response r; if (int e = call(FXP_READLINK, w, r)) return e; return name_reply(r, out);
}

static int handle_reply(const Response& r, std::string& handle) {
    if (r.type == FXP_STATUS) { Reader rd(r.body); uint32_t c = rd.u32(); return rd.ok() && c ? int(c) : PROTOCOL_ERROR; }
    if (r.type != FXP_HANDLE) return PROTOCOL_ERROR;
    Reader rd(r.body);
    handle = rd.str(256);
    return rd.ok() && !handle.empty() ? OK : PROTOCOL_ERROR;
}
int Client::opendir(const std::string& p, std::string& h) { Writer w; w.str(p); Response r; if (int e = call(FXP_OPENDIR, w, r)) return e; return handle_reply(r, h); }
int Client::open(const std::string& p, uint32_t flags, const Attrs& a, std::string& h) {
    Writer w; w.str(p).u32(flags); encode_attrs(w, a); Response r; if (int e = call(FXP_OPEN, w, r)) return e; return handle_reply(r, h);
}
int Client::close(const std::string& h) { Writer w; w.str(h); return simple(FXP_CLOSE, w); }

int Client::readdir(const std::string& h, std::vector<DirEntry>& out) {
    Writer w; w.str(h); Response r;
    if (int e = call(FXP_READDIR, w, r)) return e;
    if (r.type == FXP_STATUS) return status_of(r, true);
    if (r.type != FXP_NAME) return PROTOCOL_ERROR;
    Reader rd(r.body);
    uint32_t n = rd.u32();
    if (n > 100000) return PROTOCOL_ERROR;
    for (uint32_t i = 0; i < n; ++i) {
        DirEntry e;
        e.name = rd.str(kMaxNameLen); e.longname = rd.str(kMaxNameLen);
        if (!decode_attrs(rd, e.attrs)) return PROTOCOL_ERROR;
        out.push_back(std::move(e));
    }
    return OK;
}

int Client::listdir(const std::string& path, std::vector<DirEntry>& out) {
    std::string h;
    if (int e = opendir(path, h)) return e;
    int rc = OK;
    for (;;) {
        std::vector<DirEntry> page;
        int e = readdir(h, page);
        if (e == END_OF_FILE) break;
        if (e) { rc = e; break; }
        for (auto& d : page) {
            // Guest-supplied names are untrusted: never accept anything that is not a single component.
            if (d.name.empty() || d.name == "." || d.name == ".." || d.name.find('/') != std::string::npos ||
                d.name.find('\0') != std::string::npos) continue;
            if (out.size() >= kMaxDirEntries) { rc = TOO_LARGE; break; }
            out.push_back(std::move(d));
        }
        if (rc) break;
    }
    if (rc != OK && is_connection_error(rc)) return rc;
    close(h);
    return rc;
}

int Client::read(const std::string& h, uint64_t off, uint32_t len, std::string& out) {
    Writer w; w.str(h).u64(off).u32(len);
    Response r;
    if (int e = call(FXP_READ, w, r, opt_.data_timeout_ms)) return e;
    if (r.type == FXP_STATUS) return status_of(r, true);
    if (r.type != FXP_DATA) return PROTOCOL_ERROR;
    Reader rd(r.body);
    out = rd.str();
    return rd.ok() && out.size() <= len ? OK : PROTOCOL_ERROR;
}

int Client::write(const std::string& h, uint64_t off, const void* data, size_t n) {
    return write_all(h, off, data, n);
}

int Client::read_range(const std::string& h, uint64_t off, uint64_t len,
                       const std::function<bool(uint64_t, const char*, size_t)>& sink) {
    struct Out { uint32_t id; uint64_t off; uint32_t len; };
    uint64_t cur = off, end = off + len;
    while (cur < end) {
        std::deque<Out> q;
        uint64_t next = cur;
        int result = OK;
        bool restart = false;
        auto drain = [&] { for (auto& o : q) { Response d; wait(o.id, d, opt_.data_timeout_ms); } q.clear(); };
        while ((next < end || !q.empty()) && result == OK && !restart) {
            while (int(q.size()) < opt_.window && next < end) {
                uint32_t n = uint32_t(std::min<uint64_t>(kReadChunk, end - next));
                Writer w; w.str(h).u64(next).u32(n);
                uint32_t id;
                if (int e = send(FXP_READ, w, id)) { result = e; break; }
                q.push_back({id, next, n});
                next += n;
            }
            if (result != OK || q.empty()) break;
            Out o = q.front(); q.pop_front();
            Response r;
            if (int e = wait(o.id, r, opt_.data_timeout_ms)) { result = e; break; }
            if (r.type == FXP_STATUS) { int c = status_of(r, true); result = c ? c : PROTOCOL_ERROR; break; }
            if (r.type != FXP_DATA) { result = PROTOCOL_ERROR; break; }
            Reader rd(r.body);
            uint32_t n = rd.u32();
            if (!rd.ok() || n > o.len || n > rd.remaining()) { result = PROTOCOL_ERROR; break; }
            if (!sink(o.off, reinterpret_cast<const char*>(rd.ptr()), n)) { result = CANCELLED; break; }
            cur = o.off + n;
            if (n < o.len) { restart = true; if (n == 0) result = PROTOCOL_ERROR; }   // short read: re-request the tail
        }
        drain();
        if (result != OK) return result;
        if (!restart) break;
    }
    return OK;
}

int Client::write_all(const std::string& h, uint64_t off, const void* data, size_t n) {
    const char* p = static_cast<const char*>(data);
    std::deque<uint32_t> q;
    size_t done = 0;
    int result = OK;
    while ((done < n || !q.empty()) && result == OK) {
        while (int(q.size()) < opt_.window && done < n) {
            size_t c = std::min<size_t>(kWriteChunk, n - done);
            Writer w; w.str(h).u64(off + done).u32(uint32_t(c)).raw(p + done, c);
            uint32_t id;
            if (int e = send(FXP_WRITE, w, id)) { result = e; break; }
            q.push_back(id); done += c;
        }
        if (result != OK || q.empty()) break;
        Response r;
        uint32_t id = q.front(); q.pop_front();
        if (int e = wait(id, r, opt_.data_timeout_ms)) { result = e; break; }
        int c = status_of(r, true);
        if (c) result = c;
    }
    for (auto id : q) { Response d; wait(id, d, opt_.data_timeout_ms); }
    return result;
}

// ---- Session ---------------------------------------------------------------------------------
std::string Session::last_error() const { std::lock_guard<std::mutex> lk(mu_); return last_error_; }

std::shared_ptr<Client> Session::get(int& err) {
    std::lock_guard<std::mutex> lk(mu_);
    err = OK;
    if (stopped_) { err = NO_CONNECTION; return nullptr; }
    if (client_ && client_->alive()) return client_;
    client_.reset();
    online_ = false;
    auto now = std::chrono::steady_clock::now();
    if (now < next_attempt_) { err = NO_CONNECTION; return nullptr; }
    std::unique_ptr<Transport> t = factory_();
    std::shared_ptr<Client> c;
    int rc = NO_CONNECTION;
    if (t) { c = std::make_shared<Client>(std::move(t), opt_); rc = c->handshake(); if (rc) { last_error_ = std::string(code_name(rc)) + " " + c->diagnostics(); c->close_connection(); c.reset(); } }
    else last_error_ = "could not start ssh";
    if (!c) {
        next_attempt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoff_ms_);
        backoff_ms_ = std::min(backoff_ms_ * 2, 8000);
        err = NO_CONNECTION;
        return nullptr;
    }
    backoff_ms_ = 500; last_error_.clear(); online_ = true;
    client_ = c;
    return c;
}

void Session::drop(const std::shared_ptr<Client>& c) {
    std::lock_guard<std::mutex> lk(mu_);
    if (client_ == c) { client_.reset(); online_ = false; }
    c->close_connection();
}

void Session::shutdown() {
    std::shared_ptr<Client> c;
    { std::lock_guard<std::mutex> lk(mu_); stopped_ = true; c = std::move(client_); online_ = false; }
    if (c) c->close_connection();
}

int Session::run(const std::function<int(Client&)>& fn, bool idempotent) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        int err;
        auto c = get(err);
        if (!c) return err;
        int rc = fn(*c);
        if (is_connection_error(rc)) {
            drop(c);
            if (!idempotent || attempt) return rc;
            continue;
        }
        return rc;
    }
    return NO_CONNECTION;
}

}  // namespace wsmfs
