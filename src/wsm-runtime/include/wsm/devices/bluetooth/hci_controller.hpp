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
#include <memory>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "att_server.hpp"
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
    uint16_t usb_vid = 0x0A5C, usb_pid = 0x21E8;   // the dongle's USB ids (Broadcom's Read USB Product reports them)
};

struct ControllerStats {
    uint64_t commands = 0, unknown_commands = 0, acl_from_host = 0, acl_to_host = 0, adv_reports = 0, connections = 0,
             resets = 0;
    std::vector<uint16_t> unknown_opcodes;   // first 16 distinct, for the diagnostics
    std::vector<uint16_t> vendor_opcodes;    // vendor commands (OGF 0x3F) the host sent and got answered: first 16 distinct
    std::vector<uint16_t> recent_opcodes;    // the last kRecent commands, oldest first: shows where a host's init stops
    static constexpr size_t kRecent = 12;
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
        for (auto& [h, c] : conns_) {
            if (c.req && now_ >= c.deadline) {   // Windows never answered: fail the ATT request, not the link
                c.req = 0;
                att::Pdus pdus;
                c.att->complete(att::kUnlikelyError, {}, pdus);
                send_att(c, pdus);
            }
        }
        flush_completed();
    }

    // ---- from the backend (on this thread) ----
    // An advertisement Windows received. Reported to macOS while it scans, like a radio would.
    void on_advertisement(const Advertisement& a, uint64_t now_ms) {
        now_ = now_ms;
        if (last_rssi_.size() > 1024) last_rssi_.clear();
        last_rssi_[a.addr] = a.rssi;
        if (scan_on_) report(a);
        // initiating with the accept list: connect to the first listed device heard advertising connectably,
        // as a radio would
        if (init_.active && init_.accept_list && !init_.token && (a.adv_type == 0 || a.adv_type == 1) && accept_list_.count(a.addr) &&
            !connected_to(a.addr))
            start_attempt(a.addr);
    }
    // A connect() finished: status 0 with the device's GATT database, or an HCI error.
    void on_connected(uint64_t token, uint8_t st, const GattTree& tree, uint64_t now_ms) {
        now_ = now_ms;
        if (cancelled_.erase(token) || !init_.active || init_.token != token) {
            if (st == hci::kOk) be_.disconnect(token);   // nobody wants it any more
            return;
        }
        init_.token = 0;
        if (st != hci::kOk) {
            // a radio keeps trying until the host cancels: so do we
            if (init_.accept_list) {
                update_backend_scan();   // wait for the next advertisement of a listed device
            } else {
                const uint32_t id = next_timer_id_++;
                add_timer(2000, id, [this] {
                    if (init_.active && !init_.token) start_attempt(init_.peer);
                });
            }
            return;
        }
        Conn c;
        c.handle = alloc_handle();
        c.token = token;
        c.peer = init_.peer;
        c.interval = init_.interval;
        c.latency = init_.latency;
        c.timeout = init_.timeout;
        c.att = std::make_unique<att::Server>(tree, cfg_.att_mtu);
        const uint16_t h = c.handle;
        conns_.emplace(h, std::move(c));
        const Conn& cc = conns_.at(h);
        init_ = {};
        update_backend_scan();
        stats_.connections++;
        le_event(hci::kLeConnectionComplete, hci::Writer().u8(hci::kOk).u16(h).u8(0).u8(cc.peer.type).u48(cc.peer.value)
                                                 .u16(cc.interval).u16(cc.latency).u16(cc.timeout).u8(0).b);
    }
    // Windows lost or closed a connection.
    void on_disconnected(uint64_t token, uint8_t reason, uint64_t now_ms) {
        now_ = now_ms;
        for (auto it = conns_.begin(); it != conns_.end(); ++it) {
            if (it->second.token != token) continue;
            event(hci::kEvDisconnectionComplete, hci::Writer().u8(hci::kOk).u16(it->first).u8(reason).b);
            conns_.erase(it);
            return;
        }
    }
    // A read/write/subscribe finished: att_error 0, or an ATT error code; `value` for reads.
    void on_gatt_result(uint64_t token, uint32_t req, uint8_t att_error, const std::vector<uint8_t>& value, uint64_t now_ms) {
        now_ = now_ms;
        Conn* c = by_token(token);
        if (!c || req == 0 || c->req != req) return;   // late (timed out) or for a write command
        c->req = 0;
        att::Pdus pdus;
        c->att->complete(att_error, value, pdus);
        send_att(*c, pdus);
    }
    // A notification or indication Windows received for a characteristic macOS subscribed to.
    void on_value(uint64_t token, uint32_t char_ref, const std::vector<uint8_t>& value, uint64_t now_ms) {
        now_ = now_ms;
        Conn* c = by_token(token);
        if (!c) return;
        att::Pdus pdus;
        c->att->on_value(char_ref, value, pdus);
        send_att(*c, pdus);
    }

    // ---- output ----
    std::deque<hci::Packet>& out() { return out_; }
    const ControllerStats& stats() const { return stats_; }
    bool scanning() const { return scan_on_; }
    size_t connection_count() const { return conns_.size(); }
    bool initiating() const { return init_.active; }

private:
    struct Conn {
        uint16_t handle = 0;
        uint64_t token = 0;
        Address peer;
        uint16_t interval = 0x0018, latency = 0, timeout = 0x0048;
        std::unique_ptr<att::Server> att;
        std::vector<uint8_t> rx;        // L2CAP frame being reassembled from macOS's ACL fragments
        uint32_t req = 0;               // backend request the ATT server waits for (0 none)
        uint64_t deadline = 0;
        uint16_t completed = 0;         // ACL packets from macOS since the last Number Of Completed Packets
    };
    struct Initiating {
        bool active = false, accept_list = false;
        Address peer;
        uint64_t token = 0;             // the backend attempt running (0 none)
        uint16_t interval = 0x0018, latency = 0, timeout = 0x0048;
    };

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
        for (auto& [h, c] : conns_) be_.disconnect(c.token);
        conns_.clear();
        if (init_.token) be_.disconnect(init_.token);
        init_ = {};
        cancelled_.clear();
        update_backend_scan();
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
        if (stats_.recent_opcodes.size() == ControllerStats::kRecent) stats_.recent_opcodes.erase(stats_.recent_opcodes.begin());
        stats_.recent_opcodes.push_back(opcode);
        if ((opcode >> 10) == 0x3F && cfg_.manufacturer == 15 && broadcom_vendor(opcode, r)) {
            note_opcode(stats_.vendor_opcodes, opcode);
            return;
        }
        if (!dispatch(opcode, r)) {
            stats_.unknown_commands++;
            note_opcode(stats_.unknown_opcodes, opcode);
            complete_status(opcode, hci::kUnknownCommand);
        }
    }
    static void note_opcode(std::vector<uint16_t>& v, uint16_t opcode) {
        if (v.size() < 16 && std::find(v.begin(), v.end(), opcode) == v.end()) v.push_back(opcode);
    }

    // Broadcom vendor commands (identities bcm20702 and apple), answered as a BCM20702 in its ROM firmware would,
    // so a host that sets the chip up (Linux btbcm, Apple's BlueTool) finds nothing wrong. Firmware ("patch RAM")
    // download is accepted and ignored: there is no chip to patch. Others stay Unknown HCI Command.
    bool broadcom_vendor(uint16_t opcode, hci::Reader& r) {
        using hci::Writer;
        switch (opcode) {
        case 0xFC01: {   // Write BD_ADDR
            std::array<uint8_t, 6> a{};
            for (auto& x : a) x = r.u8();
            if (!r.ok()) return complete_status(opcode, hci::kInvalidParams), true;
            cfg_.bd_addr = a;
            complete_status(opcode, hci::kOk);
            return true;
        }
        case 0xFC18:     // Update UART Baud Rate
        case 0xFC1C:     // Write SCO PCM Int Param
        case 0xFC1E:     // Write PCM Data Format Param
        case 0xFC27:     // Write Sleep Mode
        case 0xFC2E:     // Download Minidriver
        case 0xFC4C:     // Write RAM (a patch RAM record)
        case 0xFC4E:     // Launch RAM (the patch is "running"; the host sends HCI Reset next)
        case 0xFC57:     // Set ACL Priority
        case 0xFC6D:     // Write I2S PCM Interface Param
            complete_status(opcode, hci::kOk);
            return true;
        case 0xFC5A:     // Read USB Product
            complete(opcode, Writer().u8(hci::kOk).u16(cfg_.usb_vid).u16(cfg_.usb_pid).b);
            return true;
        case 0xFC6E:     // Read Controller Features: none of the optional ones
            complete(opcode, Writer().u8(hci::kOk).u16(0).u16(0).u16(0).u16(0).b);
            return true;
        case 0xFC79:     // Read Verbose Config Version Info: chip id 63 (BCM20702), ROM build 0 (no patch loaded)
            complete(opcode, Writer().u8(hci::kOk).u8(63).u8(0).u16(0).u16(0).b);
            return true;
        case 0xFCFE: {   // Read FW Info (info type) -> status, type, length, value
            // macOS's bluetoothd (bcm_vsc.c _BCM_ReadFWInfo, step initVSCmdReadFWInfoCurrentUHEModeCB) sends type 4
            // after Read Verbose Config and needs status 0, type 4 and a value of 2 (normal mode). Anything else is
            // "Bluetooth Controller in UHE mode" or a failed step: the stack init ends and bluetoothd is relaunched.
            const uint8_t type = r.u8();
            if (!r.ok()) return complete_status(opcode, hci::kInvalidParams), true;
            if (type == 4) complete(opcode, {hci::kOk, type, 1, 2});
            else complete(opcode, {hci::kOk, type, 0});   // no other info: an empty value
            return true;
        }
        default:
            return false;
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
        const bool want = scan_on_ || (init_.active && init_.accept_list && !init_.token);
        const bool active = scan_on_ && scan_active_;
        if (want == backend_scanning_ && active == backend_active_) return;
        backend_scanning_ = want;
        backend_active_ = active;
        be_.scan(want, active);
    }

    // ---- connections ----
    Conn* by_token(uint64_t token) {
        for (auto& [h, c] : conns_)
            if (c.token == token) return &c;
        return nullptr;
    }
    Conn* by_handle(uint16_t h) {
        auto it = conns_.find(h);
        return it == conns_.end() ? nullptr : &it->second;
    }
    bool connected_to(const Address& a) const {
        for (const auto& [h, c] : conns_)
            if (c.peer == a) return true;
        return false;
    }
    uint16_t alloc_handle() {
        for (int i = 0; i < 0x0EFF; i++) {
            const uint16_t h = next_handle_;
            next_handle_ = static_cast<uint16_t>(next_handle_ >= 0x0EFF ? 0x0040 : next_handle_ + 1);
            if (!conns_.count(h)) return h;
        }
        return 0x0040;
    }
    void start_attempt(const Address& a) {
        init_.token = next_token_++;
        init_.peer = a;
        update_backend_scan();
        be_.connect(init_.token, a);
    }

    void le_create_connection(hci::Reader& r) {
        r.u16();   // scan interval
        r.u16();   // scan window
        const uint8_t policy = r.u8();
        Address peer;
        peer.type = r.u8();
        peer.value = r.u48();
        r.u8();    // own address type
        r.u16();   // interval min
        const uint16_t interval = r.u16(), latency = r.u16(), timeout = r.u16();
        r.u16();
        r.u16();   // CE lengths
        if (!r.ok() || policy > 1 || (policy == 0 && peer.type > 1)) {
            status(hci::kLeCreateConnection, hci::kInvalidParams);
            return;
        }
        if (init_.active) {
            status(hci::kLeCreateConnection, hci::kDisallowed);
            return;
        }
        if (policy == 0 && connected_to(peer)) {
            status(hci::kLeCreateConnection, hci::kConnectionExists);
            return;
        }
        status(hci::kLeCreateConnection, hci::kOk);
        init_ = {};
        init_.active = true;
        init_.accept_list = policy == 1;
        init_.interval = interval;
        init_.latency = latency;
        init_.timeout = timeout;
        if (policy == 0) start_attempt(peer);
        else update_backend_scan();
    }

    void le_create_connection_cancel() {
        if (!init_.active) {
            complete_status(hci::kLeCreateConnectionCancel, hci::kDisallowed);
            return;
        }
        if (init_.token) {
            cancelled_.insert(init_.token);
            be_.disconnect(init_.token);
        }
        const Address peer = init_.peer;
        init_ = {};
        update_backend_scan();
        complete_status(hci::kLeCreateConnectionCancel, hci::kOk);
        le_event(hci::kLeConnectionComplete,
                 hci::Writer().u8(hci::kUnknownConnection).u16(0).u8(0).u8(peer.type).u48(peer.value).u16(0).u16(0).u16(0).u8(0).b);
    }

    void connection_command(uint16_t opcode, hci::Reader& r) {
        using namespace hci;
        const uint16_t h = r.u16();
        Conn* c = by_handle(h);
        if (!r.ok() || !c) {
            status(opcode, r.ok() ? kUnknownConnection : kInvalidParams);
            return;
        }
        switch (opcode) {
        case kDisconnect: {
            r.u8();   // the reason macOS gives is for the peer; Windows closes its side
            status(opcode, kOk);
            be_.disconnect(c->token);
            conns_.erase(h);
            event(kEvDisconnectionComplete, Writer().u8(kOk).u16(h).u8(kLocalHostTerminated).b);
            return;
        }
        case kLeConnectionUpdate: {
            // Windows chooses the connection parameters; macOS is told its wish was granted
            r.u16();
            const uint16_t max = r.u16(), lat = r.u16(), to = r.u16();
            if (!r.ok()) {
                status(opcode, kInvalidParams);
                return;
            }
            status(opcode, kOk);
            c->interval = max;
            c->latency = lat;
            c->timeout = to;
            le_event(kLeConnectionUpdateComplete, Writer().u8(kOk).u16(h).u16(max).u16(lat).u16(to).b);
            return;
        }
        case kLeReadRemoteFeatures:
            status(opcode, kOk);
            le_event(kLeRemoteFeaturesComplete, Writer().u8(kOk).u16(h).u64(0x01).b);
            return;
        case kReadRemoteVersion:
            status(opcode, kOk);
            event(kEvRemoteVersionComplete, Writer().u8(kOk).u16(h).u8(6).u16(0xFFFF).u16(0).b);
            return;
        case kLeSetPhy:
            status(opcode, kOk);
            le_event(kLePhyUpdateComplete, Writer().u8(kOk).u16(h).u8(1).u8(1).b);
            return;
        }
    }

    void connection_query(uint16_t opcode, hci::Reader& r) {
        using namespace hci;
        const uint16_t h = r.u16();
        const Conn* c = by_handle(h);
        const uint8_t st = c ? kOk : kUnknownConnection;
        Writer w;
        w.u8(st).u16(h);
        switch (opcode) {
        case kReadRssi: {
            int8_t rssi = -60;
            if (c) {
                auto it = last_rssi_.find(c->peer);
                if (it != last_rssi_.end() && it->second != 127) rssi = it->second;
            }
            w.i8(rssi);
            break;
        }
        case kReadTxPowerLevel: w.i8(0); break;
        case kLeReadChannelMap: w.bytes(std::array<uint8_t, 5>{0xFF, 0xFF, 0xFF, 0xFF, 0x1F}); break;
        case kLeReadPhy: w.u8(1).u8(1); break;
        case kReadLinkSupervisionTimeout: w.u16(c ? c->timeout : 0); break;
        default: break;   // LE Set Data Length, Write Link Supervision Timeout: status and handle
        }
        complete(opcode, w.b);
    }

    // ---- ACL and L2CAP ----
    void acl_from_host(std::span<const uint8_t> p) {
        stats_.acl_from_host++;
        hci::Reader r(p);
        const uint16_t hdr = r.u16(), len = r.u16();
        const auto payload = r.take(len);
        if (!r.ok()) return;
        Conn* c = by_handle(hdr & 0x0FFF);
        if (!c) return;   // a link that is gone: dropped (its buffers were freed by Disconnection Complete)
        c->completed++;
        const uint8_t pb = (hdr >> 12) & 3;
        if (pb == 0 || pb == 2) {        // first fragment
            c->rx.assign(payload.begin(), payload.end());
        } else if (pb == 1 && !c->rx.empty()) {
            c->rx.insert(c->rx.end(), payload.begin(), payload.end());
        } else {
            return;
        }
        if (c->rx.size() < 4) return;
        const size_t need = 4u + (c->rx[0] | c->rx[1] << 8);
        if (need > 4u + 1024u) {         // larger than any ATT/signalling PDU this controller accepts
            c->rx.clear();
            return;
        }
        if (c->rx.size() < need) return;
        const uint16_t cid = static_cast<uint16_t>(c->rx[2] | c->rx[3] << 8);
        const std::vector<uint8_t> pdu(c->rx.begin() + 4, c->rx.begin() + static_cast<std::ptrdiff_t>(need));
        c->rx.clear();
        l2cap(*c, cid, pdu);
    }

    void l2cap(Conn& c, uint16_t cid, const std::vector<uint8_t>& pdu) {
        if (cid == 0x0004) {   // ATT
            att::Pdus out;
            att::Op op;
            c.att->on_pdu(pdu, out, op);
            send_att(c, out);
            if (op.type == att::Op::Type::None) return;
            if (op.type == att::Op::Type::WriteCmd) {
                be_.write(c.token, 0, op.ref, std::move(op.value), false);
                return;
            }
            c.req = next_req_++;
            if (next_req_ == 0) next_req_ = 1;
            c.deadline = now_ + 25000;   // under ATT's 30 s transaction timeout
            if (op.type == att::Op::Type::Read) be_.read(c.token, c.req, op.ref);
            else if (op.type == att::Op::Type::Write) be_.write(c.token, c.req, op.ref, std::move(op.value), true);
            else be_.subscribe(c.token, c.req, op.ref, op.cccd);
        } else if (cid == 0x0005) {   // LE signalling
            if (pdu.size() < 4) return;
            const uint8_t code = pdu[0], id = pdu[1];
            if (code == 0x01 || code == 0x13 || code == 0x15 || code == 0x07) return;   // rejects and responses
            if (code == 0x14)   // LE credit based connection: no L2CAP channels through Windows
                send_l2cap(c, 0x0005, {0x15, id, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x00});
            else
                send_l2cap(c, 0x0005, {0x01, id, 2, 0, 0x00, 0x00});   // command not understood
        } else if (cid == 0x0006) {   // SMP: Windows does any pairing, with its own UI (docs)
            if (!pdu.empty() && pdu[0] == 0x01) send_l2cap(c, 0x0006, {0x05, 0x05});   // Pairing Failed: not supported
        }
    }

    void send_att(Conn& c, const att::Pdus& pdus) {
        for (const auto& p : pdus) send_l2cap(c, 0x0004, p);
    }

    void send_l2cap(Conn& c, uint16_t cid, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> frame = {static_cast<uint8_t>(payload.size()), static_cast<uint8_t>(payload.size() >> 8),
                                      static_cast<uint8_t>(cid), static_cast<uint8_t>(cid >> 8)};
        frame.insert(frame.end(), payload.begin(), payload.end());
        const size_t max = std::max<size_t>(cfg_.acl_mtu, 27);
        for (size_t off = 0; off < frame.size(); off += max) {
            const size_t n = std::min(max, frame.size() - off);
            const uint16_t hdr = static_cast<uint16_t>(c.handle | (off == 0 ? 0x2000 : 0x1000));   // PB: first / continuing
            hci::Packet p{hci::kAclPacket, {static_cast<uint8_t>(hdr), static_cast<uint8_t>(hdr >> 8), static_cast<uint8_t>(n),
                                            static_cast<uint8_t>(n >> 8)}};
            p.data.insert(p.data.end(), frame.begin() + static_cast<std::ptrdiff_t>(off), frame.begin() + static_cast<std::ptrdiff_t>(off + n));
            out_.push_back(std::move(p));
            stats_.acl_to_host++;
        }
    }

    // Number Of Completed Packets for what macOS sent: its ACL buffers are free again.
    void flush_completed() {
        hci::Writer w;
        uint8_t n = 0;
        w.u8(0);
        for (auto& [h, c] : conns_) {
            if (!c.completed) continue;
            w.u16(h).u16(c.completed);
            c.completed = 0;
            n++;
        }
        if (!n) return;
        w.b[0] = n;
        event(hci::kEvNumCompletedPackets, w.b);
    }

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
    std::map<Address, int8_t> last_rssi_;

    std::map<uint16_t, Conn> conns_;
    Initiating init_;
    std::set<uint64_t> cancelled_;      // attempts macOS cancelled; their late success is closed again
    uint64_t next_token_ = 1;
    uint16_t next_handle_ = 0x0040;
    uint32_t next_req_ = 1;
};

} // namespace wsm::devices::bt
