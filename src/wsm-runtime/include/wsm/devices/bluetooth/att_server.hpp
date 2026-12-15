#pragma once
// att_server.hpp - the GATT proxy of wsmd's Bluetooth controller emulator (docs/virtual-devices.md, "Bluetooth").
// Once Windows has connected to a peripheral, macOS talks ATT (the GATT client protocol, Core Vol 3 Part F) to it over
// L2CAP channel 4. Windows does not let an app send raw ATT, so this plays the peripheral's ATT server:
//
//   discovery          answered here, from the GATT database Windows read at connect time (handles are laid out here,
//                      deterministically: the same database always gets the same handles, so macOS's cache holds)
//   read, write        turned into one backend call each (WinRT ReadValueAsync / WriteValueWithResultAsync)
//   CCCD (0x2902)      a write subscribes through Windows; values Windows receives become notifications/indications
//   long values        Windows reads whole values: Read Blob is served from the value read at offset 0;
//                      Prepare/Execute Write are collected here and written in one go
//
// Pure C++20, single threaded (the controller's thread), unit-tested on Linux (tests/bus/wsm_bt_tests.cpp).
#include <algorithm>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "ble_backend.hpp"

namespace wsm::devices::bt::att {

// opcodes
constexpr uint8_t kErrorRsp = 0x01, kMtuReq = 0x02, kMtuRsp = 0x03, kFindInfoReq = 0x04, kFindInfoRsp = 0x05,
                  kFindByTypeReq = 0x06, kFindByTypeRsp = 0x07, kReadByTypeReq = 0x08, kReadByTypeRsp = 0x09,
                  kReadReq = 0x0A, kReadRsp = 0x0B, kReadBlobReq = 0x0C, kReadBlobRsp = 0x0D, kReadMultiReq = 0x0E,
                  kReadByGroupReq = 0x10, kReadByGroupRsp = 0x11, kWriteReq = 0x12, kWriteRsp = 0x13,
                  kPrepWriteReq = 0x16, kPrepWriteRsp = 0x17, kExecWriteReq = 0x18, kExecWriteRsp = 0x19,
                  kNotify = 0x1B, kIndicate = 0x1D, kConfirm = 0x1E, kWriteCmd = 0x52;
// error codes
constexpr uint8_t kInvalidHandle = 0x01, kReadNotPermitted = 0x02, kWriteNotPermitted = 0x03, kInvalidPdu = 0x04,
                  kInsufficientAuthentication = 0x05, kRequestNotSupported = 0x06, kInvalidOffset = 0x07,
                  kInsufficientAuthorization = 0x08, kPrepareQueueFull = 0x09, kAttributeNotFound = 0x0A,
                  kInvalidValueLength = 0x0D, kUnlikelyError = 0x0E, kUnsupportedGroupType = 0x10;
// GATT declaration types
constexpr uint16_t kPrimaryService = 0x2800, kSecondaryService = 0x2801, kInclude = 0x2802, kCharacteristic = 0x2803,
                   kCccd = 0x2902;
constexpr uint16_t kDefaultMtu = 23;

enum class Kind : uint8_t { Service, CharDecl, Value, Descriptor, Cccd };

struct Attr {
    uint16_t handle = 0;
    Kind kind = Kind::Service;
    Uuid type;
    std::vector<uint8_t> value;   // declarations only (services, characteristic declarations)
    uint16_t end = 0;             // services: last handle of the group
    uint32_t ref = 0;             // value/descriptor: the backend's ref; CCCD: its characteristic's ref
    uint8_t props = 0;            // value: characteristic properties
    uint16_t value_handle = 0;    // CCCD: the characteristic value it configures
};

// A backend call the server needs before it can answer.
struct Op {
    enum class Type : uint8_t { None, Read, Write, WriteCmd, Subscribe } type = Type::None;
    uint32_t ref = 0;
    std::vector<uint8_t> value;
    uint16_t cccd = 0;
};

using Pdus = std::vector<std::vector<uint8_t>>;

class Server {
public:
    explicit Server(const GattTree& tree, uint16_t max_mtu = 247) : max_mtu_(std::clamp<uint16_t>(max_mtu, kDefaultMtu, 517)) {
        uint32_t h = 1;
        auto add = [&](Attr a) {
            if (h > 0xFFFF) return uint16_t{0};
            a.handle = static_cast<uint16_t>(h++);
            attrs_.push_back(std::move(a));
            return attrs_.back().handle;
        };
        for (const auto& svc : tree) {
            if (h + 1 > 0xFFFF) break;
            const size_t si = attrs_.size();
            add({0, Kind::Service, Uuid::from16(svc.primary ? kPrimaryService : kSecondaryService), svc.uuid.wire(), 0, 0, 0, 0});
            for (const auto& ch : svc.characteristics) {
                if (h + 2 > 0xFFFF) break;
                const auto vh = static_cast<uint16_t>(h + 1);
                std::vector<uint8_t> decl = {ch.props, static_cast<uint8_t>(vh), static_cast<uint8_t>(vh >> 8)};
                const auto w = ch.uuid.wire();
                decl.insert(decl.end(), w.begin(), w.end());
                add({0, Kind::CharDecl, Uuid::from16(kCharacteristic), decl, 0, 0, 0, 0});
                add({0, Kind::Value, ch.uuid, {}, 0, ch.ref, ch.props, 0});
                value_of_char_[ch.ref] = vh;
                bool cccd = false;
                for (const auto& d : ch.descriptors) {
                    if (d.uuid.is(kCccd)) {
                        if (cccd) continue;   // one per characteristic
                        cccd = true;
                        add({0, Kind::Cccd, d.uuid, {}, 0, ch.ref, 0, vh});
                    } else {
                        add({0, Kind::Descriptor, d.uuid, {}, 0, d.ref, 0, 0});
                    }
                }
                if (!cccd && (ch.props & 0x30)) add({0, Kind::Cccd, Uuid::from16(kCccd), {}, 0, ch.ref, 0, vh});
            }
            attrs_[si].end = attrs_.back().handle;
        }
    }

    uint16_t mtu() const { return mtu_; }
    bool pending() const { return pend_.active; }
    const std::vector<Attr>& attrs() const { return attrs_; }
    uint16_t cccd(uint32_t char_ref) const {
        auto it = value_of_char_.find(char_ref);
        if (it == value_of_char_.end()) return 0;
        auto c = cccd_.find(it->second);
        return c == cccd_.end() ? 0 : c->second;
    }

    // A PDU from macOS (the GATT client). PDUs to send back now go to `out`; `op` says which backend call to make (the
    // answer then comes from complete()).
    void on_pdu(std::span<const uint8_t> p, Pdus& out, Op& op) {
        op = {};
        if (p.empty()) return;
        const uint8_t code = p[0];
        if (code == kConfirm) {   // macOS confirmed an indication: send the next one
            in_flight_indication_ = false;
            send_queued_indication(out);
            return;
        }
        const bool command = code & 0x40;
        if (command) {
            if (code == kWriteCmd) write_cmd(p, op);
            return;   // other commands (signed write) are ignored, as a server may
        }
        if (is_response(code)) return;   // the peripheral never asks macOS anything through this proxy
        if (pend_.active) return;        // one request at a time (ATT); a client that does not wait is ignored
        switch (code) {
        case kMtuReq: mtu_req(p, out); return;
        case kFindInfoReq: find_info(p, out); return;
        case kFindByTypeReq: find_by_type(p, out); return;
        case kReadByTypeReq: read_by_type(p, out, op); return;
        case kReadReq: read(p, out, op, false); return;
        case kReadBlobReq: read(p, out, op, true); return;
        case kReadByGroupReq: read_by_group(p, out); return;
        case kWriteReq: write_req(p, out, op); return;
        case kPrepWriteReq: prepare_write(p, out); return;
        case kExecWriteReq: execute_write(p, out, op); return;
        default: out.push_back(error(code, 0, kRequestNotSupported)); return;
        }
    }

    // The backend answered the pending request (att_error 0 = success, else an ATT error code).
    void complete(uint8_t err, const std::vector<uint8_t>& value, Pdus& out) {
        if (!pend_.active) return;
        const Pending pd = pend_;
        pend_ = {};
        if (err) {
            out.push_back(error(pd.opcode, pd.handle, err));
            return;
        }
        switch (pd.opcode) {
        case kReadReq:
            cache_[pd.handle] = value;
            out.push_back(slice(kReadRsp, value, 0));
            return;
        case kReadBlobReq:
            cache_[pd.handle] = value;
            if (pd.offset > value.size()) out.push_back(error(kReadBlobReq, pd.handle, kInvalidOffset));
            else out.push_back(slice(kReadBlobRsp, value, pd.offset));
            return;
        case kReadByTypeReq: {
            const size_t n = std::min<size_t>({value.size(), static_cast<size_t>(mtu_) - 4, 253});
            std::vector<uint8_t> r = {kReadByTypeRsp, static_cast<uint8_t>(2 + n), lo(pd.handle), hi(pd.handle)};
            r.insert(r.end(), value.begin(), value.begin() + static_cast<std::ptrdiff_t>(n));
            out.push_back(std::move(r));
            return;
        }
        case kWriteReq:
            if (pd.subscribe) cccd_[pd.value_handle] = pd.cccd;
            out.push_back({kWriteRsp});
            return;
        case kExecWriteReq:
            out.push_back({kExecWriteRsp});
            return;
        }
    }

    // A value Windows received for a characteristic: a notification or indication for macOS, if it subscribed.
    void on_value(uint32_t char_ref, const std::vector<uint8_t>& v, Pdus& out) {
        auto it = value_of_char_.find(char_ref);
        if (it == value_of_char_.end()) return;
        const uint16_t vh = it->second;
        const uint16_t c = cccd_.count(vh) ? cccd_[vh] : 0;
        const size_t n = std::min<size_t>(v.size(), static_cast<size_t>(mtu_) - 3);
        std::vector<uint8_t> pdu = {static_cast<uint8_t>((c & 1) ? kNotify : kIndicate), lo(vh), hi(vh)};
        pdu.insert(pdu.end(), v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n));
        if (c & 1) {
            out.push_back(std::move(pdu));
        } else if (c & 2) {
            if (queued_.size() < 32) queued_.push_back(std::move(pdu));
            send_queued_indication(out);
        }
    }

private:
    struct Pending {
        bool active = false;
        uint8_t opcode = 0;
        uint16_t handle = 0, offset = 0;
        bool subscribe = false;
        uint16_t value_handle = 0, cccd = 0;
    };

    static uint8_t lo(uint16_t v) { return static_cast<uint8_t>(v); }
    static uint8_t hi(uint16_t v) { return static_cast<uint8_t>(v >> 8); }
    static uint16_t u16(std::span<const uint8_t> p, size_t i) { return static_cast<uint16_t>(p[i] | p[i + 1] << 8); }
    static bool is_response(uint8_t c) {
        return c == kErrorRsp || c == kMtuRsp || c == kFindInfoRsp || c == kFindByTypeRsp || c == kReadByTypeRsp || c == kReadRsp ||
               c == kReadBlobRsp || c == 0x0F || c == kReadByGroupRsp || c == kWriteRsp || c == kPrepWriteRsp || c == kExecWriteRsp ||
               c == kNotify || c == kIndicate;
    }
    static std::vector<uint8_t> error(uint8_t req, uint16_t handle, uint8_t err) { return {kErrorRsp, req, lo(handle), hi(handle), err}; }
    std::vector<uint8_t> slice(uint8_t rsp, const std::vector<uint8_t>& v, size_t off) const {
        std::vector<uint8_t> r = {rsp};
        const size_t n = std::min<size_t>(v.size() - std::min(off, v.size()), static_cast<size_t>(mtu_) - 1);
        r.insert(r.end(), v.begin() + static_cast<std::ptrdiff_t>(std::min(off, v.size())),
                 v.begin() + static_cast<std::ptrdiff_t>(std::min(off, v.size()) + n));
        return r;
    }
    const Attr* find(uint16_t h) const {
        if (h == 0 || h > attrs_.size()) return nullptr;   // handles are 1..N, in order
        return &attrs_[h - 1];
    }
    // Start/end handle check shared by the range requests. False = error already sent.
    static bool range_ok(uint8_t code, uint16_t start, uint16_t end, Pdus& out) {
        if (start == 0 || start > end) {
            out.push_back(error(code, start, kInvalidHandle));
            return false;
        }
        return true;
    }
    void begin(uint8_t opcode, uint16_t handle, uint16_t offset = 0) { pend_ = {true, opcode, handle, offset, false, 0, 0}; }

    void mtu_req(std::span<const uint8_t> p, Pdus& out) {
        if (p.size() != 3) {
            out.push_back(error(kMtuReq, 0, kInvalidPdu));
            return;
        }
        mtu_ = std::clamp<uint16_t>(std::min(u16(p, 1), max_mtu_), kDefaultMtu, max_mtu_);
        out.push_back({kMtuRsp, lo(max_mtu_), hi(max_mtu_)});
    }

    void find_info(std::span<const uint8_t> p, Pdus& out) {
        if (p.size() != 5) {
            out.push_back(error(kFindInfoReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t start = u16(p, 1), end = u16(p, 3);
        if (!range_ok(kFindInfoReq, start, end, out)) return;
        std::vector<uint8_t> r = {kFindInfoRsp, 0};
        size_t ulen = 0;
        for (const auto& a : attrs_) {
            if (a.handle < start || a.handle > end) continue;
            const auto w = a.type.wire();
            if (ulen == 0) {
                ulen = w.size();
                r[1] = ulen == 2 ? 1 : 2;
            }
            if (w.size() != ulen || r.size() + 2 + ulen > mtu_) break;
            r.push_back(lo(a.handle));
            r.push_back(hi(a.handle));
            r.insert(r.end(), w.begin(), w.end());
        }
        if (ulen == 0) out.push_back(error(kFindInfoReq, start, kAttributeNotFound));
        else out.push_back(std::move(r));
    }

    void find_by_type(std::span<const uint8_t> p, Pdus& out) {
        if (p.size() < 7) {
            out.push_back(error(kFindByTypeReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t start = u16(p, 1), end = u16(p, 3);
        if (!range_ok(kFindByTypeReq, start, end, out)) return;
        const Uuid type = Uuid::from16(u16(p, 5));
        const auto want = p.subspan(7);
        std::vector<uint8_t> r = {kFindByTypeRsp};
        for (const auto& a : attrs_) {
            if (a.handle < start || a.handle > end || !(a.type == type)) continue;
            if (a.kind != Kind::Service && a.kind != Kind::CharDecl) continue;   // only declarations are known here
            bool match;
            Uuid x, y;
            if (a.kind == Kind::Service && Uuid::from_wire(want.data(), want.size(), x) && Uuid::from_wire(a.value.data(), a.value.size(), y))
                match = x == y;   // a 16-bit UUID may be asked for in its 128-bit form
            else
                match = std::equal(want.begin(), want.end(), a.value.begin(), a.value.end());
            if (!match) continue;
            if (r.size() + 4 > mtu_) break;
            const uint16_t group_end = a.kind == Kind::Service ? a.end : a.handle;
            r.insert(r.end(), {lo(a.handle), hi(a.handle), lo(group_end), hi(group_end)});
        }
        if (r.size() == 1) out.push_back(error(kFindByTypeReq, start, kAttributeNotFound));
        else out.push_back(std::move(r));
    }

    // Entries "handle + declaration value" of one length, as many as fit (Read By Type / Read By Group Type).
    template <class Entry>
    void list_response(uint8_t code, uint8_t rsp, uint16_t start, Entry entry, Pdus& out, uint16_t end, const Uuid& type) {
        std::vector<uint8_t> r = {rsp, 0};
        size_t elen = 0;
        for (const auto& a : attrs_) {
            if (a.handle < start || a.handle > end || !(a.type == type)) continue;
            const auto e = entry(a);
            if (e.empty()) continue;
            if (elen == 0) {
                elen = e.size();
                r[1] = static_cast<uint8_t>(elen);
            }
            if (e.size() != elen || r.size() + elen > mtu_) break;
            r.insert(r.end(), e.begin(), e.end());
        }
        if (elen == 0) out.push_back(error(code, start, kAttributeNotFound));
        else out.push_back(std::move(r));
    }

    void read_by_group(std::span<const uint8_t> p, Pdus& out) {
        Uuid type;
        if ((p.size() != 7 && p.size() != 21) || !Uuid::from_wire(p.data() + 5, p.size() - 5, type)) {
            out.push_back(error(kReadByGroupReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t start = u16(p, 1), end = u16(p, 3);
        if (!range_ok(kReadByGroupReq, start, end, out)) return;
        if (!type.is(kPrimaryService) && !type.is(kSecondaryService)) {
            out.push_back(error(kReadByGroupReq, start, kUnsupportedGroupType));
            return;
        }
        list_response(kReadByGroupReq, kReadByGroupRsp, start, [](const Attr& a) {
            std::vector<uint8_t> e = {lo(a.handle), hi(a.handle), lo(a.end), hi(a.end)};
            e.insert(e.end(), a.value.begin(), a.value.end());
            return e;
        }, out, end, type);
    }

    void read_by_type(std::span<const uint8_t> p, Pdus& out, Op& op) {
        Uuid type;
        if ((p.size() != 7 && p.size() != 21) || !Uuid::from_wire(p.data() + 5, p.size() - 5, type)) {
            out.push_back(error(kReadByTypeReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t start = u16(p, 1), end = u16(p, 3);
        if (!range_ok(kReadByTypeReq, start, end, out)) return;
        if (type.is(kCharacteristic) || type.is(kPrimaryService) || type.is(kSecondaryService) || type.is(kInclude)) {
            list_response(kReadByTypeReq, kReadByTypeRsp, start, [](const Attr& a) {
                std::vector<uint8_t> e = {lo(a.handle), hi(a.handle)};
                e.insert(e.end(), a.value.begin(), a.value.end());
                return e;
            }, out, end, type);
            return;
        }
        // "Read Using Characteristic UUID": the first matching value (or descriptor) in the range
        for (const auto& a : attrs_) {
            if (a.handle < start || a.handle > end || !(a.type == type)) continue;
            if (a.kind == Kind::Cccd) {
                const uint16_t c = cccd_.count(a.value_handle) ? cccd_[a.value_handle] : 0;
                out.push_back({kReadByTypeRsp, 4, lo(a.handle), hi(a.handle), lo(c), hi(c)});
                return;
            }
            if (a.kind == Kind::Value && !(a.props & 0x02)) {
                out.push_back(error(kReadByTypeReq, a.handle, kReadNotPermitted));
                return;
            }
            if (a.kind != Kind::Value && a.kind != Kind::Descriptor) continue;
            begin(kReadByTypeReq, a.handle);
            op = {Op::Type::Read, a.ref, {}, 0};
            return;
        }
        out.push_back(error(kReadByTypeReq, start, kAttributeNotFound));
    }

    void read(std::span<const uint8_t> p, Pdus& out, Op& op, bool blob) {
        const uint8_t code = blob ? kReadBlobReq : kReadReq;
        if (p.size() != (blob ? 5u : 3u)) {
            out.push_back(error(code, 0, kInvalidPdu));
            return;
        }
        const uint16_t h = u16(p, 1), off = blob ? u16(p, 3) : 0;
        const Attr* a = find(h);
        if (!a) {
            out.push_back(error(code, h, kInvalidHandle));
            return;
        }
        auto local = [&](const std::vector<uint8_t>& v) {
            if (off > v.size()) out.push_back(error(code, h, kInvalidOffset));
            else out.push_back(slice(blob ? kReadBlobRsp : kReadRsp, v, off));
        };
        switch (a->kind) {
        case Kind::Service:
        case Kind::CharDecl:
            local(a->value);
            return;
        case Kind::Cccd: {
            const uint16_t c = cccd_.count(a->value_handle) ? cccd_[a->value_handle] : 0;
            local({lo(c), hi(c)});
            return;
        }
        case Kind::Value:
            if (!(a->props & 0x02)) {
                out.push_back(error(code, h, kReadNotPermitted));
                return;
            }
            break;
        case Kind::Descriptor:
            break;
        }
        if (blob && off > 0) {   // the rest of a long value: from the copy read at offset 0
            auto c = cache_.find(h);
            if (c != cache_.end()) {
                local(c->second);
                return;
            }
        }
        begin(code, h, off);
        op = {Op::Type::Read, a->ref, {}, 0};
    }

    void write_req(std::span<const uint8_t> p, Pdus& out, Op& op) {
        if (p.size() < 3) {
            out.push_back(error(kWriteReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t h = u16(p, 1);
        const Attr* a = find(h);
        if (!a) {
            out.push_back(error(kWriteReq, h, kInvalidHandle));
            return;
        }
        const std::vector<uint8_t> v(p.begin() + 3, p.end());
        if (v.size() > 512) {
            out.push_back(error(kWriteReq, h, kInvalidValueLength));
            return;
        }
        switch (a->kind) {
        case Kind::Service:
        case Kind::CharDecl:
            out.push_back(error(kWriteReq, h, kWriteNotPermitted));
            return;
        case Kind::Cccd: {
            if (v.size() != 2) {
                out.push_back(error(kWriteReq, h, kInvalidValueLength));
                return;
            }
            const Attr* val = find(a->value_handle);
            uint16_t c = static_cast<uint16_t>(v[0] | v[1] << 8);
            c &= static_cast<uint16_t>(((val->props & 0x10) ? 1 : 0) | ((val->props & 0x20) ? 2 : 0));
            if (c == 3) c = 1;   // both asked: notifications (Windows takes one mode per characteristic)
            begin(kWriteReq, h);
            pend_.subscribe = true;
            pend_.value_handle = a->value_handle;
            pend_.cccd = c;
            op = {Op::Type::Subscribe, a->ref, {}, c};
            return;
        }
        case Kind::Value:
            if (!(a->props & 0x08)) {
                out.push_back(error(kWriteReq, h, kWriteNotPermitted));
                return;
            }
            break;
        case Kind::Descriptor:
            break;
        }
        cache_.erase(h);
        begin(kWriteReq, h);
        op = {Op::Type::Write, a->ref, v, 0};
    }

    void write_cmd(std::span<const uint8_t> p, Op& op) {
        if (p.size() < 3) return;
        const Attr* a = find(u16(p, 1));
        if (!a || a->kind != Kind::Value || !(a->props & 0x04) || p.size() - 3 > 512) return;   // no answer to a command
        cache_.erase(a->handle);
        op = {Op::Type::WriteCmd, a->ref, std::vector<uint8_t>(p.begin() + 3, p.end()), 0};
    }

    void prepare_write(std::span<const uint8_t> p, Pdus& out) {
        if (p.size() < 5) {
            out.push_back(error(kPrepWriteReq, 0, kInvalidPdu));
            return;
        }
        const uint16_t h = u16(p, 1), off = u16(p, 3);
        const Attr* a = find(h);
        if (!a) {
            out.push_back(error(kPrepWriteReq, h, kInvalidHandle));
            return;
        }
        if (!(a->kind == Kind::Descriptor || (a->kind == Kind::Value && (a->props & 0x08)))) {
            out.push_back(error(kPrepWriteReq, h, kWriteNotPermitted));
            return;
        }
        size_t total = p.size() - 5;
        for (const auto& q : prepared_) total += q.data.size();
        if (prepared_.size() >= 64 || total > 1024) {
            out.push_back(error(kPrepWriteReq, h, kPrepareQueueFull));
            return;
        }
        prepared_.push_back({h, off, std::vector<uint8_t>(p.begin() + 5, p.end())});
        std::vector<uint8_t> r(p.begin(), p.end());
        r[0] = kPrepWriteRsp;
        out.push_back(std::move(r));
    }

    void execute_write(std::span<const uint8_t> p, Pdus& out, Op& op) {
        if (p.size() != 2 || p[1] > 1) {
            out.push_back(error(kExecWriteReq, 0, kInvalidPdu));
            return;
        }
        auto queue = std::move(prepared_);
        prepared_.clear();
        if (p[1] == 0 || queue.empty()) {
            out.push_back({kExecWriteRsp});
            return;
        }
        // One attribute, written from offset 0 in order: what long writes are. Anything else is refused.
        const uint16_t h = queue.front().handle;
        std::vector<uint8_t> v;
        for (const auto& q : queue) {
            if (q.handle != h) {
                out.push_back(error(kExecWriteReq, q.handle, kRequestNotSupported));
                return;
            }
            if (q.offset != v.size()) {
                out.push_back(error(kExecWriteReq, h, kInvalidOffset));
                return;
            }
            v.insert(v.end(), q.data.begin(), q.data.end());
        }
        if (v.size() > 512) {
            out.push_back(error(kExecWriteReq, h, kInvalidValueLength));
            return;
        }
        cache_.erase(h);
        begin(kExecWriteReq, h);
        op = {Op::Type::Write, find(h)->ref, std::move(v), 0};
    }

    void send_queued_indication(Pdus& out) {
        if (in_flight_indication_ || queued_.empty()) return;
        out.push_back(std::move(queued_.front()));
        queued_.erase(queued_.begin());
        in_flight_indication_ = true;
    }

    struct Prepared {
        uint16_t handle, offset;
        std::vector<uint8_t> data;
    };

    std::vector<Attr> attrs_;
    std::map<uint32_t, uint16_t> value_of_char_;          // characteristic ref -> value handle
    std::map<uint16_t, uint16_t> cccd_;                   // value handle -> CCCD bits macOS set
    std::map<uint16_t, std::vector<uint8_t>> cache_;      // last whole value read, for Read Blob
    std::vector<Prepared> prepared_;
    Pdus queued_;                                         // indications waiting for macOS's confirmation
    bool in_flight_indication_ = false;
    Pending pend_;
    uint16_t max_mtu_, mtu_ = kDefaultMtu;
};

} // namespace wsm::devices::bt::att
