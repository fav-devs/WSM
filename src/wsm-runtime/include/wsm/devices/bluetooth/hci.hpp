#pragma once
// hci.hpp - HCI vocabulary for wsmd's Bluetooth controller emulator (docs/virtual-devices.md, "Bluetooth"): opcodes,
// events, error codes, a little-endian reader/writer, the Supported Commands bitmap, and AES-128 for LE Encrypt.
// Pure C++20, tested on Linux (tests/bus/wsm_bt_tests.cpp). Numbers are from the Bluetooth Core Specification,
// Vol 4 Part E (HCI) and Vol 2 Part D (error codes).
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace wsm::devices::bt::hci {

constexpr uint16_t op(uint16_t ogf, uint16_t ocf) { return static_cast<uint16_t>(ogf << 10 | ocf); }
constexpr uint16_t ogf_of(uint16_t opcode) { return opcode >> 10; }

// ---- commands ----
// link control (OGF 1)
constexpr uint16_t kInquiry = op(1, 0x01), kInquiryCancel = op(1, 0x02), kCreateConnection = op(1, 0x05),
                   kDisconnect = op(1, 0x06), kCreateConnectionCancel = op(1, 0x08), kAcceptConnection = op(1, 0x09),
                   kRejectConnection = op(1, 0x0A), kLinkKeyReply = op(1, 0x0B), kLinkKeyNegReply = op(1, 0x0C),
                   kRemoteNameRequest = op(1, 0x19), kRemoteNameCancel = op(1, 0x1A), kReadRemoteFeatures = op(1, 0x1B),
                   kReadRemoteVersion = op(1, 0x1D);
// link policy (OGF 2)
constexpr uint16_t kReadDefaultLinkPolicy = op(2, 0x0E), kWriteDefaultLinkPolicy = op(2, 0x0F);
// controller & baseband (OGF 3)
constexpr uint16_t kSetEventMask = op(3, 0x01), kReset = op(3, 0x03), kSetEventFilter = op(3, 0x05),
                   kReadPinType = op(3, 0x09), kWritePinType = op(3, 0x0A), kReadStoredLinkKey = op(3, 0x0D),
                   kWriteStoredLinkKey = op(3, 0x11), kDeleteStoredLinkKey = op(3, 0x12), kWriteLocalName = op(3, 0x13),
                   kReadLocalName = op(3, 0x14), kReadConnAcceptTimeout = op(3, 0x15), kWriteConnAcceptTimeout = op(3, 0x16),
                   kReadPageTimeout = op(3, 0x17), kWritePageTimeout = op(3, 0x18), kReadScanEnable = op(3, 0x19),
                   kWriteScanEnable = op(3, 0x1A), kReadPageScanActivity = op(3, 0x1B), kWritePageScanActivity = op(3, 0x1C),
                   kReadInquiryScanActivity = op(3, 0x1D), kWriteInquiryScanActivity = op(3, 0x1E),
                   kReadAuthEnable = op(3, 0x1F), kWriteAuthEnable = op(3, 0x20), kReadClassOfDevice = op(3, 0x23),
                   kWriteClassOfDevice = op(3, 0x24), kReadVoiceSetting = op(3, 0x25), kWriteVoiceSetting = op(3, 0x26),
                   kReadTxPowerLevel = op(3, 0x2D), kSetCtrlToHostFlowControl = op(3, 0x31), kHostBufferSize = op(3, 0x33),
                   kHostNumCompletedPackets = op(3, 0x35), kReadLinkSupervisionTimeout = op(3, 0x36),
                   kWriteLinkSupervisionTimeout = op(3, 0x37), kReadNumSupportedIac = op(3, 0x38),
                   kReadCurrentIacLap = op(3, 0x39), kWriteCurrentIacLap = op(3, 0x3A), kSetAfhHostChannelClass = op(3, 0x3F),
                   kReadInquiryScanType = op(3, 0x42), kWriteInquiryScanType = op(3, 0x43), kReadInquiryMode = op(3, 0x44),
                   kWriteInquiryMode = op(3, 0x45), kReadPageScanType = op(3, 0x46), kWritePageScanType = op(3, 0x47),
                   kReadAfhAssessmentMode = op(3, 0x48), kWriteAfhAssessmentMode = op(3, 0x49),
                   kReadExtInquiryResponse = op(3, 0x51), kWriteExtInquiryResponse = op(3, 0x52),
                   kReadSimplePairingMode = op(3, 0x55), kWriteSimplePairingMode = op(3, 0x56),
                   kReadInquiryRspTxPower = op(3, 0x58), kWriteInquiryTxPower = op(3, 0x59),
                   kReadErroneousDataReporting = op(3, 0x5A), kWriteErroneousDataReporting = op(3, 0x5B),
                   kSetEventMaskPage2 = op(3, 0x63), kReadLeHostSupport = op(3, 0x6C), kWriteLeHostSupport = op(3, 0x6D),
                   kReadScHostSupport = op(3, 0x79), kWriteScHostSupport = op(3, 0x7A);
// informational (OGF 4), status (OGF 5)
constexpr uint16_t kReadLocalVersion = op(4, 0x01), kReadLocalCommands = op(4, 0x02), kReadLocalFeatures = op(4, 0x03),
                   kReadLocalExtFeatures = op(4, 0x04), kReadBufferSize = op(4, 0x05), kReadBdAddr = op(4, 0x09),
                   kReadRssi = op(5, 0x05);
// LE (OGF 8)
constexpr uint16_t kLeSetEventMask = op(8, 0x01), kLeReadBufferSize = op(8, 0x02), kLeReadLocalFeatures = op(8, 0x03),
                   kLeSetRandomAddress = op(8, 0x05), kLeSetAdvParams = op(8, 0x06), kLeReadAdvTxPower = op(8, 0x07),
                   kLeSetAdvData = op(8, 0x08), kLeSetScanRspData = op(8, 0x09), kLeSetAdvEnable = op(8, 0x0A),
                   kLeSetScanParams = op(8, 0x0B), kLeSetScanEnable = op(8, 0x0C), kLeCreateConnection = op(8, 0x0D),
                   kLeCreateConnectionCancel = op(8, 0x0E), kLeReadAcceptListSize = op(8, 0x0F),
                   kLeClearAcceptList = op(8, 0x10), kLeAddToAcceptList = op(8, 0x11), kLeRemoveFromAcceptList = op(8, 0x12),
                   kLeConnectionUpdate = op(8, 0x13), kLeSetHostChannelClass = op(8, 0x14), kLeReadChannelMap = op(8, 0x15),
                   kLeReadRemoteFeatures = op(8, 0x16), kLeEncrypt = op(8, 0x17), kLeRand = op(8, 0x18),
                   kLeStartEncryption = op(8, 0x19), kLeLtkReply = op(8, 0x1A), kLeLtkNegReply = op(8, 0x1B),
                   kLeReadSupportedStates = op(8, 0x1C), kLeSetDataLength = op(8, 0x22),
                   kLeReadSuggestedDataLength = op(8, 0x23), kLeWriteSuggestedDataLength = op(8, 0x24),
                   kLeAddToResolvingList = op(8, 0x27), kLeRemoveFromResolvingList = op(8, 0x28),
                   kLeClearResolvingList = op(8, 0x29), kLeReadResolvingListSize = op(8, 0x2A),
                   kLeSetAddressResolution = op(8, 0x2D), kLeSetRpaTimeout = op(8, 0x2E), kLeReadMaxDataLength = op(8, 0x2F),
                   kLeReadPhy = op(8, 0x30), kLeSetDefaultPhy = op(8, 0x31), kLeSetPhy = op(8, 0x32);

// ---- events ----
constexpr uint8_t kEvInquiryComplete = 0x01, kEvConnectionComplete = 0x03, kEvDisconnectionComplete = 0x05,
                  kEvRemoteNameComplete = 0x07, kEvRemoteVersionComplete = 0x0C, kEvCommandComplete = 0x0E,
                  kEvCommandStatus = 0x0F, kEvNumCompletedPackets = 0x13, kEvLeMeta = 0x3E;
constexpr uint8_t kLeConnectionComplete = 0x01, kLeAdvertisingReport = 0x02, kLeConnectionUpdateComplete = 0x03,
                  kLeRemoteFeaturesComplete = 0x04, kLeDataLengthChange = 0x07, kLePhyUpdateComplete = 0x0C;

// ---- error codes ----
constexpr uint8_t kOk = 0x00, kUnknownCommand = 0x01, kUnknownConnection = 0x02, kPageTimeout = 0x04,
                  kKeyMissing = 0x06, kMemoryFull = 0x07, kConnectionTimeout = 0x08, kConnectionExists = 0x0B,
                  kDisallowed = 0x0C, kUnsupportedFeature = 0x11, kInvalidParams = 0x12, kRemoteUserTerminated = 0x13,
                  kLocalHostTerminated = 0x16, kUnsupportedRemoteFeature = 0x1A, kConnectionFailedEstablish = 0x3E;

// H4 packet indicators (wsm_bt_link.h WSMBT_*)
constexpr uint8_t kCommandPacket = 1, kAclPacket = 2, kScoPacket = 3, kEventPacket = 4;

struct Packet {
    uint8_t type = 0;
    std::vector<uint8_t> data;
};

class Writer {
public:
    Writer& u8(uint8_t v) { b.push_back(v); return *this; }
    Writer& i8(int8_t v) { return u8(static_cast<uint8_t>(v)); }
    Writer& u16(uint16_t v) { return u8(static_cast<uint8_t>(v)).u8(static_cast<uint8_t>(v >> 8)); }
    Writer& u24(uint32_t v) { return u16(static_cast<uint16_t>(v)).u8(static_cast<uint8_t>(v >> 16)); }
    Writer& u32(uint32_t v) { return u16(static_cast<uint16_t>(v)).u16(static_cast<uint16_t>(v >> 16)); }
    Writer& u48(uint64_t v) { return u32(static_cast<uint32_t>(v)).u16(static_cast<uint16_t>(v >> 32)); }
    Writer& u64(uint64_t v) { return u32(static_cast<uint32_t>(v)).u32(static_cast<uint32_t>(v >> 32)); }
    Writer& bytes(std::span<const uint8_t> s) { b.insert(b.end(), s.begin(), s.end()); return *this; }
    Writer& zeros(size_t n) { b.insert(b.end(), n, 0); return *this; }
    std::vector<uint8_t> b;
};

// Bounds-checked: reading past the end returns zeros and clears ok().
class Reader {
public:
    explicit Reader(std::span<const uint8_t> s) : s_(s) {}
    uint8_t u8() { if (i_ + 1 > s_.size()) { ok_ = false; i_ = s_.size(); return 0; } return s_[i_++]; }
    uint16_t u16() { uint16_t lo = u8(); return static_cast<uint16_t>(lo | u8() << 8); }
    uint32_t u24() { uint32_t lo = u16(); return lo | static_cast<uint32_t>(u8()) << 16; }
    uint32_t u32() { uint32_t lo = u16(); return lo | static_cast<uint32_t>(u16()) << 16; }
    uint64_t u48() { uint64_t lo = u32(); return lo | static_cast<uint64_t>(u16()) << 32; }
    uint64_t u64() { uint64_t lo = u32(); return lo | static_cast<uint64_t>(u32()) << 32; }
    std::span<const uint8_t> take(size_t n) {
        if (i_ + n > s_.size()) { ok_ = false; i_ = s_.size(); return {}; }
        auto r = s_.subspan(i_, n);
        i_ += n;
        return r;
    }
    std::span<const uint8_t> rest() { return take(s_.size() - i_); }
    size_t left() const { return s_.size() - i_; }
    bool ok() const { return ok_; }

private:
    std::span<const uint8_t> s_;
    size_t i_ = 0;
    bool ok_ = true;
};

// Position of a command in the Supported Commands bitmap (Read Local Supported Commands, Core Vol 4 Part E 6.27).
struct CommandBit {
    uint16_t opcode;
    uint8_t octet, bit;
    bool classic;   // BR/EDR only: listed only when the Classic stub is on
};
inline constexpr CommandBit kCommandBits[] = {
    {kInquiry, 0, 0, true}, {kInquiryCancel, 0, 1, true}, {kCreateConnection, 0, 4, true}, {kDisconnect, 0, 5, false},
    {kCreateConnectionCancel, 0, 7, true}, {kAcceptConnection, 1, 0, true}, {kRejectConnection, 1, 1, true},
    {kLinkKeyReply, 1, 2, true}, {kLinkKeyNegReply, 1, 3, true}, {kRemoteNameRequest, 2, 3, true},
    {kRemoteNameCancel, 2, 4, true}, {kReadRemoteVersion, 2, 7, false}, {kReadDefaultLinkPolicy, 5, 3, true},
    {kWriteDefaultLinkPolicy, 5, 4, true}, {kSetEventMask, 5, 6, false}, {kReset, 5, 7, false},
    {kSetEventFilter, 6, 0, true}, {kReadPinType, 6, 2, true}, {kWritePinType, 6, 3, true},
    {kReadStoredLinkKey, 6, 5, true}, {kWriteStoredLinkKey, 6, 6, true}, {kDeleteStoredLinkKey, 6, 7, true},
    {kWriteLocalName, 7, 0, true}, {kReadLocalName, 7, 1, true}, {kReadConnAcceptTimeout, 7, 2, true},
    {kWriteConnAcceptTimeout, 7, 3, true}, {kReadPageTimeout, 7, 4, true}, {kWritePageTimeout, 7, 5, true},
    {kReadScanEnable, 7, 6, true}, {kWriteScanEnable, 7, 7, true}, {kReadPageScanActivity, 8, 0, true},
    {kWritePageScanActivity, 8, 1, true}, {kReadInquiryScanActivity, 8, 2, true}, {kWriteInquiryScanActivity, 8, 3, true},
    {kReadAuthEnable, 8, 4, true}, {kWriteAuthEnable, 8, 5, true}, {kReadClassOfDevice, 9, 0, true},
    {kWriteClassOfDevice, 9, 1, true}, {kReadVoiceSetting, 9, 2, true}, {kWriteVoiceSetting, 9, 3, true},
    {kReadTxPowerLevel, 10, 2, false}, {kSetCtrlToHostFlowControl, 10, 5, false}, {kHostBufferSize, 10, 6, false},
    {kHostNumCompletedPackets, 10, 7, false}, {kReadLinkSupervisionTimeout, 11, 0, true},
    {kWriteLinkSupervisionTimeout, 11, 1, true}, {kReadNumSupportedIac, 11, 2, true}, {kReadCurrentIacLap, 11, 3, true},
    {kWriteCurrentIacLap, 11, 4, true}, {kSetAfhHostChannelClass, 12, 1, true}, {kReadInquiryScanType, 12, 4, true},
    {kWriteInquiryScanType, 12, 5, true}, {kReadInquiryMode, 12, 6, true}, {kWriteInquiryMode, 12, 7, true},
    {kReadPageScanType, 13, 0, true}, {kWritePageScanType, 13, 1, true}, {kReadAfhAssessmentMode, 13, 2, true},
    {kWriteAfhAssessmentMode, 13, 3, true}, {kReadLocalVersion, 14, 3, false}, {kReadLocalFeatures, 14, 5, false},
    {kReadLocalExtFeatures, 14, 6, false}, {kReadBufferSize, 14, 7, false}, {kReadBdAddr, 15, 1, false},
    {kReadRssi, 15, 5, false}, {kReadExtInquiryResponse, 17, 0, true}, {kWriteExtInquiryResponse, 17, 1, true},
    {kReadSimplePairingMode, 17, 5, true}, {kWriteSimplePairingMode, 17, 6, true}, {kReadInquiryRspTxPower, 18, 0, true},
    {kWriteInquiryTxPower, 18, 1, true}, {kReadErroneousDataReporting, 18, 2, true},
    {kWriteErroneousDataReporting, 18, 3, true}, {kSetEventMaskPage2, 22, 2, false}, {kReadLeHostSupport, 24, 5, false},
    {kWriteLeHostSupport, 24, 6, false}, {kLeSetEventMask, 25, 0, false}, {kLeReadBufferSize, 25, 1, false},
    {kLeReadLocalFeatures, 25, 2, false}, {kLeSetRandomAddress, 25, 4, false}, {kLeSetAdvParams, 25, 5, false},
    {kLeReadAdvTxPower, 25, 6, false}, {kLeSetAdvData, 25, 7, false}, {kLeSetScanRspData, 26, 0, false},
    {kLeSetAdvEnable, 26, 1, false}, {kLeSetScanParams, 26, 2, false}, {kLeSetScanEnable, 26, 3, false},
    {kLeCreateConnection, 26, 4, false}, {kLeCreateConnectionCancel, 26, 5, false}, {kLeReadAcceptListSize, 26, 6, false},
    {kLeClearAcceptList, 26, 7, false}, {kLeAddToAcceptList, 27, 0, false}, {kLeRemoveFromAcceptList, 27, 1, false},
    {kLeConnectionUpdate, 27, 2, false}, {kLeSetHostChannelClass, 27, 3, false}, {kLeReadChannelMap, 27, 4, false},
    {kLeReadRemoteFeatures, 27, 5, false}, {kLeEncrypt, 27, 6, false}, {kLeRand, 27, 7, false},
    {kLeStartEncryption, 28, 0, false}, {kLeLtkReply, 28, 1, false}, {kLeLtkNegReply, 28, 2, false},
    {kLeReadSupportedStates, 28, 3, false},
};

inline std::array<uint8_t, 64> supported_commands(bool classic) {
    std::array<uint8_t, 64> m{};
    for (const auto& c : kCommandBits)
        if (classic || !c.classic) m[c.octet] |= static_cast<uint8_t>(1u << c.bit);
    return m;
}

// ---- AES-128 (FIPS-197), encryption only: LE Encrypt. Byte order as in FIPS-197 (most significant byte first). ----
namespace aes_detail {
inline constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d,
    0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
    0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf, 0xd0, 0xef, 0xaa, 0xfb,
    0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d,
    0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
    0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9,
    0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};
inline uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
} // namespace aes_detail

inline std::array<uint8_t, 16> aes128_encrypt(const std::array<uint8_t, 16>& key, const std::array<uint8_t, 16>& in) {
    using namespace aes_detail;
    uint8_t rk[176];
    for (int i = 0; i < 16; i++) rk[i] = key[static_cast<size_t>(i)];
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
        if (i % 16 == 0) {
            const uint8_t t0 = t[0];
            t[0] = static_cast<uint8_t>(kSbox[t[1]] ^ rcon);
            t[1] = kSbox[t[2]];
            t[2] = kSbox[t[3]];
            t[3] = kSbox[t0];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++) rk[i + j] = static_cast<uint8_t>(rk[i + j - 16] ^ t[j]);
    }
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = static_cast<uint8_t>(in[static_cast<size_t>(i)] ^ rk[i]);
    for (int round = 1; round <= 10; round++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[i] = kSbox[s[i]];
        // ShiftRows: state is column-major (s[4*c + r])
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) s[4 * c + r] = t[4 * ((c + r) % 4) + r];
        if (round != 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t* col = s + 4 * c;
                const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3], all = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                col[0] = static_cast<uint8_t>(a0 ^ all ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
                col[1] = static_cast<uint8_t>(a1 ^ all ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
                col[2] = static_cast<uint8_t>(a2 ^ all ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
                col[3] = static_cast<uint8_t>(a3 ^ all ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
            }
        }
        for (int i = 0; i < 16; i++) s[i] = static_cast<uint8_t>(s[i] ^ rk[16 * round + i]);
    }
    std::array<uint8_t, 16> out{};
    for (int i = 0; i < 16; i++) out[static_cast<size_t>(i)] = s[i];
    return out;
}

} // namespace wsm::devices::bt::hci
