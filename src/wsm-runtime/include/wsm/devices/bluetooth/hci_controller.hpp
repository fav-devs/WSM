#pragma once
// hci_controller.hpp - wsmd's emulated Bluetooth controller for the Mac (docs/virtual-devices.md, "Bluetooth").
// macOS's Bluetooth stack sends HCI packets to QEMU's wsm-bt USB dongle, which relays them here (wsm_bt_link.h); this
// answers them like a Bluetooth 4.0 dual-mode controller would, and does the radio work through Windows (BleBackend:
// WinRT), so Windows keeps its own Bluetooth radio.
//
//   Bluetooth LE     scanning, connections and GATT are bridged to Windows.
//   Classic (BR/EDR) answered as present but empty (classic_stub): inquiry finds nothing, pages time out. macOS's
//                    stack expects a dual-mode controller, so this is safer than announcing LE only.
//   Advertising      accepted and ignored: the Mac is never seen by other devices.
//
// Pure C++20, single threaded, no Windows APIs: unit-tested on Linux (tests/bus/wsm_bt_tests.cpp). The caller feeds it
// packets from macOS (from_host), backend results (on_*), and the time (tick); it collects packets for macOS (out()).
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "ble_backend.hpp"
#include "hci.hpp"

namespace wsm::devices::bt {

struct ControllerConfig {
    std::array<uint8_t, 6> bd_addr{0x01, 0x00, 0x5E, 0x5A, 0x4D, 0x57};   // wire order (little endian)
    // Read Local Version Information. Defaults: a Broadcom BCM20702 (Bluetooth 4.0), matching the dongle identity.
    uint8_t hci_version = 6;            // 4.0
    uint16_t hci_revision = 0x1000;
    uint8_t lmp_version = 6;
    uint16_t manufacturer = 15;         // Broadcom
    uint16_t lmp_subversion = 0x220E;
    std::string name = "WSM Bluetooth";
    bool classic_stub = true;           // see above
    uint16_t acl_mtu = 1021, acl_packets = 8;   // Read Buffer Size (shared by BR/EDR and LE: LE Read Buffer Size says 0)
    uint8_t accept_list_size = 32;
    uint16_t att_mtu = 247;             // largest ATT MTU offered to the Mac
};

struct ControllerStats {
    uint64_t commands = 0, unknown_commands = 0, acl_from_host = 0, acl_to_host = 0, adv_reports = 0, connections = 0,
             resets = 0;
    std::vector<uint16_t> unknown_opcodes;   // first 16 distinct, for the diagnostics
};

class Controller {
public:
    Controller(ControllerConfig cfg, BleBackend& backend) : cfg_(std::move(cfg)), be_(backend), rng_(std::random_device{}()) {
        reset_state();
    }

    // ---- input ----
    // One H4 packet from macOS (type = hci::kCommandPacket / kAclPacket / kScoPacket).
    void from_host(uint8_t type, std::span<const uint8_t> p, uint64_t now_ms) {
        now_ = now_ms;
        if (type == hci::kCommandPacket) command(p);
        else if (type == hci::kAclPacket) acl_from_host(p);
        flush_completed();
    }
    // The dongle was reset by the Mac's USB stack: forget everything, as a power cycle would. No event.
    void usb_reset(uint64_t now_ms) {
        now_ = now_ms;
        reset_state();
        out_.clear();
    }
    // Timers (classic stub results, GATT timeouts, connect retries). Call at least every 100 ms.
    void tick(uint64_t now_ms) {
        now_ = now_ms;
        for (size_t i = 0; i < timers_.size();) {
            if (timers_[i].due <= now_) {
                auto f = std::move(timers_[i].fn);
                timers_.erase(timers_.begin() + static_cast<std::ptrdiff_t>(i));
                f();
                i = 0;
            } else {
                i++;
            }
        }
        flush_completed();
    }

    // ---- from the backend (on this thread) ----
    // An advertisement Windows received. Reported to macOS while it scans, like a radio would.
    void on_advertisement(const Advertisement& a, uint64_t now_ms) {
        now_ = now_ms;
        if (scan_on_) report(a);
    }

    // ---- output ----
    std::deque<hci::Packet>& out() { return out_; }
    const ControllerStats& stats() const { return stats_; }
    bool scanning() const { return scan_on_; }

private:
    struct Timer {
        uint64_t due;
        uint32_t id;
        std::function<void()> fn;
    };

    // ---- state ----
    void reset_state() {
        event_mask_ = 0x00001FFFFFFFFFFFull;
        event_mask2_ = 0;
        le_event_mask_ = 0x1F;
        le_host_ = false;
        ssp_ = false;
        sc_host_ = false;
        scan_enable_ = 0;
        cod_ = 0;
        page_timeout_ = 0x2000;
        conn_accept_timeout_ = 0x1FA0;
        local_name_ = cfg_.name;
        eir_.assign(240, 0);
        set_scan(false, false, false);
        scan_type_active_ = false;
        accept_list_.clear();
        timers_.clear();
        inquiry_timer_ = 0;
        stats_.resets++;
    }

    void add_timer(uint64_t delay_ms, uint32_t id, std::function<void()> fn) { timers_.push_back({now_ + delay_ms, id, std::move(fn)}); }
    void cancel_timer(uint32_t id) {
        std::erase_if(timers_, [id](const Timer& t) { return t.id == id; });
    }

    // ---- events ----
    bool event_enabled(uint8_t code) const {
        if (code == hci::kEvCommandComplete || code == hci::kEvCommandStatus || code == hci::kEvNumCompletedPackets) return true;
        return code >= 1 && code <= 64 && (event_mask_ >> (code - 1)) & 1u;
    }
    bool le_enabled(uint8_t sub) const { return event_enabled(hci::kEvLeMeta) && sub >= 1 && sub <= 64 && (le_event_mask_ >> (sub - 1)) & 1u; }

    void event(uint8_t code, const std::vector<uint8_t>& params) {
        if (!event_enabled(code)) return;
        hci::Packet p{hci::kEventPacket, {code, static_cast<uint8_t>(params.size())}};
        p.data.insert(p.data.end(), params.begin(), params.end());
        out_.push_back(std::move(p));
    }
    void le_event(uint8_t sub, const std::vector<uint8_t>& params) {
        if (!le_enabled(sub)) return;
        std::vector<uint8_t> v{sub};
        v.insert(v.end(), params.begin(), params.end());
        event(hci::kEvLeMeta, v);
    }
    void complete(uint16_t opcode, const std::vector<uint8_t>& ret) {
        std::vector<uint8_t> v{1, static_cast<uint8_t>(opcode), static_cast<uint8_t>(opcode >> 8)};   // 1 = can take a command
        v.insert(v.end(), ret.begin(), ret.end());
        event(hci::kEvCommandComplete, v);
    }
    void complete_status(uint16_t opcode, uint8_t status) { complete(opcode, {status}); }
    void status(uint16_t opcode, uint8_t st) {
        event(hci::kEvCommandStatus, {st, 1, static_cast<uint8_t>(opcode), static_cast<uint8_t>(opcode >> 8)});
    }

    // ---- commands ----
    void command(std::span<const uint8_t> p) {
        stats_.commands++;
        if (p.size() < 3 || p[2] + 3u != p.size()) return;   // the dongle checks this already
        const uint16_t opcode = static_cast<uint16_t>(p[0] | p[1] << 8);
        hci::Reader r(p.subspan(3));
        if (!dispatch(opcode, r)) {
            stats_.unknown_commands++;
            if (stats_.unknown_opcodes.size() < 16 &&
                std::find(stats_.unknown_opcodes.begin(), stats_.unknown_opcodes.end(), opcode) == stats_.unknown_opcodes.end())
                stats_.unknown_opcodes.push_back(opcode);
            complete_status(opcode, hci::kUnknownCommand);
        }
    }

    std::vector<uint8_t> local_features(uint8_t page) const {
        if (page == 1) {   // host features, as the host set them
            return {static_cast<uint8_t>((ssp_ ? 1 : 0) | (le_host_ ? 2 : 0) | (sc_host_ ? 8 : 0)), 0, 0, 0, 0, 0, 0, 0};
        }
        if (page != 0) return std::vector<uint8_t>(8, 0);
        if (cfg_.classic_stub)   // a BCM20702-like dual-mode set: LE supported (bit 38), simultaneous LE/BR-EDR (49)
            return {0xBF, 0xFE, 0x0F, 0xFE, 0xDB, 0xFF, 0x7B, 0x87};
        return {0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x80};   // LE supported, BR/EDR not supported (bit 37), ext
    }

    bool classic_only(uint16_t opcode) const {
        for (const auto& c : hci::kCommandBits)
            if (c.opcode == opcode) return c.classic;
        return false;
    }

    // Returns false for an unknown command (the caller answers Unknown HCI Command).
    bool dispatch(uint16_t opcode, hci::Reader& r) {
        using namespace hci;
        if (!cfg_.classic_stub && classic_only(opcode)) return false;
        switch (opcode) {
        // ---- controller setup ----
        case kReset:
            reset_state();
            complete_status(opcode, kOk);
            return true;
        case kSetEventMask:
            event_mask_ = r.u64();
            complete_status(opcode, r.ok() ? kOk : kInvalidParams);
            return true;
        case kSetEventMaskPage2:
            event_mask2_ = r.u64();
            complete_status(opcode, kOk);
            return true;
        case kLeSetEventMask:
            le_event_mask_ = r.u64();
            complete_status(opcode, r.ok() ? kOk : kInvalidParams);
            return true;
        case kReadLocalVersion:
            complete(opcode, Writer().u8(kOk).u8(cfg_.hci_version).u16(cfg_.hci_revision).u8(cfg_.lmp_version)
                                 .u16(cfg_.manufacturer).u16(cfg_.lmp_subversion).b);
            return true;
        case kReadLocalCommands: {
            auto m = supported_commands(cfg_.classic_stub);
            complete(opcode, Writer().u8(kOk).bytes(m).b);
            return true;
        }
        case kReadLocalFeatures:
            complete(opcode, Writer().u8(kOk).bytes(local_features(0)).b);
            return true;
        case kReadLocalExtFeatures: {
            const uint8_t page = r.u8();
            if (page > 2) complete(opcode, Writer().u8(kInvalidParams).u8(page).u8(2).zeros(8).b);
            else complete(opcode, Writer().u8(kOk).u8(page).u8(2).bytes(local_features(page)).b);
            return true;
        }
        case kReadBufferSize:
            complete(opcode, Writer().u8(kOk).u16(cfg_.acl_mtu).u8(64).u16(cfg_.acl_packets).u16(8).b);
            return true;
        case kLeReadBufferSize:   // 0: LE shares the ACL buffers above
            complete(opcode, Writer().u8(kOk).u16(0).u8(0).b);
            return true;
        case kReadBdAddr:
            complete(opcode, Writer().u8(kOk).bytes(cfg_.bd_addr).b);
            return true;
        case kLeReadLocalFeatures:   // LE encryption (the Mac never gets keys: SMP is refused, docs)
            complete(opcode, Writer().u8(kOk).u64(0x01).b);
            return true;
        case kLeReadSupportedStates:
            complete(opcode, Writer().u8(kOk).u64(0x000003FFFFFFFFFFull).b);
            return true;
        case kReadLeHostSupport:
            complete(opcode, Writer().u8(kOk).u8(le_host_ ? 1 : 0).u8(0).b);
            return true;
        case kWriteLeHostSupport:
            le_host_ = r.u8() != 0;
            complete_status(opcode, kOk);
            return true;
        case kReadSimplePairingMode:
            complete(opcode, {kOk, static_cast<uint8_t>(ssp_ ? 1 : 0)});
            return true;
        case kWriteSimplePairingMode:
            ssp_ = r.u8() != 0;
            complete_status(opcode, kOk);
            return true;
        case kReadScHostSupport:
            complete(opcode, {kOk, static_cast<uint8_t>(sc_host_ ? 1 : 0)});
            return true;
        case kWriteScHostSupport:
            sc_host_ = r.u8() != 0;
            complete_status(opcode, kOk);
            return true;
        case kWriteLocalName: {
            auto n = r.take(248);
            local_name_.assign(n.begin(), std::find(n.begin(), n.end(), uint8_t{0}));
            complete_status(opcode, kOk);
            return true;
        }
        case kReadLocalName: {
            Writer w;
            w.u8(kOk);
            for (size_t i = 0; i < 248; i++) w.u8(i < local_name_.size() ? static_cast<uint8_t>(local_name_[i]) : 0);
            complete(opcode, w.b);
            return true;
        }
        case kReadClassOfDevice:
            complete(opcode, Writer().u8(kOk).u24(cod_).b);
            return true;
        case kWriteClassOfDevice:
            cod_ = r.u24();
            complete_status(opcode, kOk);
            return true;
        case kReadScanEnable:
            complete(opcode, {kOk, scan_enable_});
            return true;
        case kWriteScanEnable:
            scan_enable_ = r.u8();
            complete_status(opcode, kOk);
            return true;
        case kReadPageTimeout:
            complete(opcode, Writer().u8(kOk).u16(page_timeout_).b);
            return true;
        case kWritePageTimeout:
            page_timeout_ = r.u16();
            complete_status(opcode, kOk);
            return true;
        case kReadConnAcceptTimeout:
            complete(opcode, Writer().u8(kOk).u16(conn_accept_timeout_).b);
            return true;
        case kWriteConnAcceptTimeout:
            conn_accept_timeout_ = r.u16();
            complete_status(opcode, kOk);
            return true;
        case kReadPageScanActivity:
        case kReadInquiryScanActivity:
            complete(opcode, Writer().u8(kOk).u16(0x0800).u16(0x0012).b);
            return true;
        case kReadAuthEnable:
        case kReadPinType:
        case kReadInquiryScanType:
        case kReadPageScanType:
        case kReadErroneousDataReporting:
            complete(opcode, {kOk, 0});
            return true;
        case kReadInquiryMode:
            complete(opcode, {kOk, 2});   // with EIR
            return true;
        case kReadAfhAssessmentMode:
            complete(opcode, {kOk, 1});
            return true;
        case kReadVoiceSetting:
            complete(opcode, Writer().u8(kOk).u16(0x0060).b);
            return true;
        case kReadDefaultLinkPolicy:
            complete(opcode, Writer().u8(kOk).u16(0x000F).b);
            return true;
        case kReadExtInquiryResponse:
            complete(opcode, Writer().u8(kOk).u8(0).bytes(eir_).b);
            return true;
        case kWriteExtInquiryResponse: {
            r.u8();
            auto e = r.take(240);
            if (r.ok()) eir_.assign(e.begin(), e.end());
            complete_status(opcode, kOk);
            return true;
        }
        case kReadInquiryRspTxPower:
            complete(opcode, {kOk, 0});
            return true;
        case kReadNumSupportedIac:
            complete(opcode, {kOk, 1});
            return true;
        case kReadCurrentIacLap:
            complete(opcode, Writer().u8(kOk).u8(1).u24(0x9E8B33).b);
            return true;
        case kReadStoredLinkKey:   // the stub never stores Classic keys
            complete(opcode, Writer().u8(kOk).u16(0).u16(0).b);
            return true;
        case kWriteStoredLinkKey:
            complete(opcode, {kOk, 0});
            return true;
        case kDeleteStoredLinkKey:
            complete(opcode, Writer().u8(kOk).u16(0).b);
            return true;
        case kSetEventFilter: case kWritePinType: case kWritePageScanActivity: case kWriteInquiryScanActivity:
        case kWriteAuthEnable: case kWriteVoiceSetting: case kWriteDefaultLinkPolicy: case kSetCtrlToHostFlowControl:
        case kHostBufferSize: case kWriteCurrentIacLap: case kSetAfhHostChannelClass: case kWriteInquiryScanType:
        case kWriteInquiryMode: case kWritePageScanType: case kWriteAfhAssessmentMode: case kWriteInquiryTxPower:
        case kWriteErroneousDataReporting: case kLeSetHostChannelClass: case kLeSetRandomAddress:
        case kLeSetAdvParams: case kLeSetAdvData: case kLeSetScanRspData: case kLeSetAdvEnable:
        case kLeClearResolvingList: case kLeSetAddressResolution: case kLeSetRpaTimeout: case kLeWriteSuggestedDataLength:
        case kLeSetDefaultPhy:
            // accepted; nothing to do (the Mac does not advertise through this controller; Windows does its own
            // address resolution)
            complete_status(opcode, kOk);
            return true;
        case kHostNumCompletedPackets:
            return true;   // no event unless there is an error
        case kLeReadAdvTxPower:
            complete(opcode, {kOk, 0});
            return true;
        case kLeReadResolvingListSize:
            complete(opcode, {kOk, 0});
            return true;
        case kLeAddToResolvingList:
        case kLeRemoveFromResolvingList:
            complete_status(opcode, kMemoryFull);
            return true;
        case kLeReadSuggestedDataLength:
            complete(opcode, Writer().u8(kOk).u16(27).u16(328).b);
            return true;
        case kLeReadMaxDataLength:
            complete(opcode, Writer().u8(kOk).u16(251).u16(2120).u16(251).u16(2120).b);
            return true;
        case kLeEncrypt: {
            auto k = r.take(16), t = r.take(16);
            if (!r.ok()) {
                complete(opcode, Writer().u8(kInvalidParams).zeros(16).b);
                return true;
            }
            // HCI carries both little endian; FIPS-197 is most significant byte first
            std::array<uint8_t, 16> key{}, in{};
            for (size_t i = 0; i < 16; i++) {
                key[i] = k[15 - i];
                in[i] = t[15 - i];
            }
            auto c = aes128_encrypt(key, in);
            std::reverse(c.begin(), c.end());
            complete(opcode, Writer().u8(kOk).bytes(c).b);
            return true;
        }
        case kLeRand:
            complete(opcode, Writer().u8(kOk).u64((static_cast<uint64_t>(rng_()) << 32) ^ rng_()).b);
            return true;

        // ---- Classic stub: present, finds nothing ----
        case kInquiry: {
            r.u24();
            const uint8_t len = r.u8();
            if (!r.ok() || len == 0 || len > 0x30) {
                status(opcode, kInvalidParams);
                return true;
            }
            status(opcode, kOk);
            cancel_timer(inquiry_timer_);
            inquiry_timer_ = next_timer_id_++;
            add_timer(std::min<uint64_t>(len * 1280ull, 10000), inquiry_timer_, [this] {
                inquiry_timer_ = 0;
                event(kEvInquiryComplete, {kOk});
            });
            return true;
        }
        case kInquiryCancel:
            if (inquiry_timer_) cancel_timer(inquiry_timer_);
            inquiry_timer_ = 0;
            complete_status(opcode, kOk);
            return true;
        case kCreateConnection: {
            const uint64_t a = r.u48();
            status(opcode, kOk);
            add_timer(std::min<uint64_t>(page_timeout_ * 625ull / 1000ull, 5000), next_timer_id_++, [this, a] {
                event(kEvConnectionComplete, Writer().u8(kPageTimeout).u16(0).u48(a).u8(1).u8(0).b);
            });
            return true;
        }
        case kCreateConnectionCancel:
            complete(opcode, Writer().u8(kUnknownConnection).u48(r.u48()).b);
            return true;
        case kRemoteNameRequest: {
            const uint64_t a = r.u48();
            status(opcode, kOk);
            add_timer(1000, next_timer_id_++, [this, a] {
                event(kEvRemoteNameComplete, Writer().u8(kPageTimeout).u48(a).zeros(248).b);
            });
            return true;
        }
        case kRemoteNameCancel:
        case kLinkKeyReply:
            complete(opcode, Writer().u8(kUnknownConnection).u48(r.u48()).b);
            return true;
        case kLinkKeyNegReply:
            complete(opcode, Writer().u8(kOk).u48(r.u48()).b);
            return true;
        case kAcceptConnection:
        case kRejectConnection:
        case kReadRemoteFeatures:
            status(opcode, kUnknownConnection);
            return true;

        // ---- LE ----
        case kLeSetScanParams: {
            const uint8_t type = r.u8();
            if (!r.ok() || type > 1) {
                complete_status(opcode, kInvalidParams);
                return true;
            }
            if (scan_on_) {
                complete_status(opcode, kDisallowed);
                return true;
            }
            scan_type_active_ = type == 1;
            complete_status(opcode, kOk);
            return true;
        }
        case kLeSetScanEnable: {
            const uint8_t on = r.u8(), dup = r.u8();
            if (!r.ok() || on > 1 || dup > 1) {
                complete_status(opcode, kInvalidParams);
                return true;
            }
            set_scan(on == 1, scan_type_active_, dup == 1);
            complete_status(opcode, kOk);
            return true;
        }
        case kLeReadAcceptListSize:
            complete(opcode, {kOk, cfg_.accept_list_size});
            return true;
        case kLeClearAcceptList:
            accept_list_.clear();
            complete_status(opcode, kOk);
            return true;
        case kLeAddToAcceptList:
        case kLeRemoveFromAcceptList: {
            Address a;
            a.type = r.u8();
            a.value = r.u48();
            if (!r.ok() || a.type > 1) {
                complete_status(opcode, kInvalidParams);
                return true;
            }
            if (opcode == kLeRemoveFromAcceptList) {
                accept_list_.erase(a);
            } else if (!accept_list_.count(a)) {
                if (accept_list_.size() >= cfg_.accept_list_size) {
                    complete_status(opcode, kMemoryFull);
                    return true;
                }
                accept_list_.insert(a);
            }
            complete_status(opcode, kOk);
            return true;
        }
        case kLeCreateConnection:
            le_create_connection(r);
            return true;
        case kLeCreateConnectionCancel:
            le_create_connection_cancel();
            return true;
        case kDisconnect:
        case kLeConnectionUpdate:
        case kLeReadRemoteFeatures:
        case kReadRemoteVersion:
        case kLeSetPhy:
            connection_command(opcode, r);
            return true;
        case kReadRssi:
        case kReadTxPowerLevel:
        case kLeReadChannelMap:
        case kLeReadPhy:
        case kLeSetDataLength:
        case kReadLinkSupervisionTimeout:
        case kWriteLinkSupervisionTimeout:
            connection_query(opcode, r);
            return true;
        case kLeStartEncryption:   // the Mac never has keys for a device (SMP is refused): there is nothing to start
            status(opcode, kKeyMissing);
            return true;
        case kLeLtkReply:
        case kLeLtkNegReply:
            complete(opcode, Writer().u8(kUnknownConnection).u16(r.u16()).b);
            return true;
        }
        return false;
    }

    // ---- scanning ----
    // Legacy advertising carries at most 31 bytes; Windows can hand over more (extended advertising). Whole AD
    // structures are kept while they fit, as a 4.0 controller could never have received the rest.
    static std::vector<uint8_t> legacy_ad(const std::vector<uint8_t>& d) {
        size_t i = 0;
        while (i < d.size()) {
            const size_t len = d[i];
            if (len == 0 || i + 1 + len > d.size() || i + 1 + len > 31) break;
            i += 1 + len;
        }
        return std::vector<uint8_t>(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(i));
    }

    void report(const Advertisement& a) {
        if (!le_enabled(hci::kLeAdvertisingReport) || a.adv_type > 4 || a.addr.type > 1) return;
        if (a.adv_type == 4 && !scan_active_) return;   // a passive scan sends no scan requests: no responses
        if (scan_filter_dup_ && !seen_.insert({a.addr, a.adv_type}).second) return;
        const auto data = legacy_ad(a.data);
        hci::Writer w;
        w.u8(1).u8(a.adv_type).u8(a.addr.type).u48(a.addr.value).u8(static_cast<uint8_t>(data.size())).bytes(data).i8(a.rssi);
        le_event(hci::kLeAdvertisingReport, w.b);
        stats_.adv_reports++;
    }


    void set_scan(bool on, bool active, bool filter_dup) {
        scan_filter_dup_ = filter_dup;
        if (on && !scan_on_) seen_.clear();
        scan_on_ = on;
        scan_active_ = active;
        update_backend_scan();
    }
    void update_backend_scan() {
        const bool want = scan_on_;
        const bool active = scan_on_ && scan_active_;
        if (want == backend_scanning_ && active == backend_active_) return;
        backend_scanning_ = want;
        backend_active_ = active;
        be_.scan(want, active);
    }

    // ---- connections (stage 3) ----
    void le_create_connection(hci::Reader& r) {
        status(hci::kLeCreateConnection, hci::kUnsupportedFeature);
        (void)r;
    }
    void le_create_connection_cancel() { complete_status(hci::kLeCreateConnectionCancel, hci::kDisallowed); }
    void connection_command(uint16_t opcode, hci::Reader& r) {
        (void)r;
        status(opcode, hci::kUnknownConnection);
    }
    void connection_query(uint16_t opcode, hci::Reader& r) {
        const uint16_t h = r.u16();
        complete(opcode, hci::Writer().u8(hci::kUnknownConnection).u16(h).b);
    }
    void acl_from_host(std::span<const uint8_t> p) {
        stats_.acl_from_host++;
        (void)p;
    }
    void flush_completed() {}

    ControllerConfig cfg_;
    BleBackend& be_;
    std::mt19937 rng_;
    uint64_t now_ = 0;
    std::deque<hci::Packet> out_;
    ControllerStats stats_;
    std::vector<Timer> timers_;
    uint32_t next_timer_id_ = 1, inquiry_timer_ = 0;

    uint64_t event_mask_ = 0, event_mask2_ = 0, le_event_mask_ = 0;
    bool le_host_ = false, ssp_ = false, sc_host_ = false;
    uint8_t scan_enable_ = 0;
    uint32_t cod_ = 0;
    uint16_t page_timeout_ = 0, conn_accept_timeout_ = 0;
    std::string local_name_;
    std::vector<uint8_t> eir_;

    bool scan_on_ = false, scan_active_ = false, scan_type_active_ = false, scan_filter_dup_ = false;
    bool backend_scanning_ = false, backend_active_ = false;
    std::set<std::pair<Address, uint8_t>> seen_;
    std::set<Address> accept_list_;
};

} // namespace wsm::devices::bt
