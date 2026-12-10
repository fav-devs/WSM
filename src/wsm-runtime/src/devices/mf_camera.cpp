// mf_camera.cpp - Media Foundation capture for the WSM Camera bus device (see include/wsm/devices/camera/mf_camera.hpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <thread>

#include "wsm/audio_input.hpp"
#include "wsm/devices/camera/mf_camera.hpp"

using Microsoft::WRL::ComPtr;

namespace wsm::devices::camera {
namespace {

std::string narrow(const wchar_t* w) {
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

struct MfInit {
    bool com, mf;
    MfInit() : com(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))), mf(SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {}
    ~MfInit() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

uint32_t fourcc_of(const GUID& sub) {
    if (sub == MFVideoFormat_NV12) return WSMBUS_FMT_NV12;
    if (sub == MFVideoFormat_YUY2) return WSMBUS_FMT_YUY2;
    if (sub == MFVideoFormat_MJPG) return WSMBUS_FMT_MJPG;
    return 0;
}

ComPtr<IMFMediaSource> open_source(const std::wstring& link, HRESULT* hr_out) {
    ComPtr<IMFAttributes> a;
    ComPtr<IMFMediaSource> src;
    HRESULT hr = MFCreateAttributes(&a, 2);
    if (SUCCEEDED(hr)) hr = a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (SUCCEEDED(hr)) hr = a->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, link.c_str());
    if (SUCCEEDED(hr)) hr = MFCreateDeviceSource(a.Get(), &src);
    if (hr_out) *hr_out = hr;
    return SUCCEEDED(hr) ? src : nullptr;
}

std::vector<NativeType> native_types(IMFSourceReader* rd) {
    std::vector<NativeType> out;
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> t;
        if (FAILED(rd->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &t))) break;
        GUID sub{};
        UINT32 w = 0, h = 0, num = 0, den = 0;
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, &num, &den);
        uint32_t fc = fourcc_of(sub);
        if (!fc || w > 0xFFFF || h > 0xFFFF) continue;
        out.push_back({fc, static_cast<uint16_t>(w), static_cast<uint16_t>(h), num, den ? den : 1});
    }
    return out;
}

// Friendly name of a camera, without activating it (MF must be started).
std::string camera_name(const std::wstring& link) {
    std::string name;
    ComPtr<IMFAttributes> a;
    IMFActivate** devs = nullptr;
    UINT32 n = 0;
    if (FAILED(MFCreateAttributes(&a, 1)) ||
        FAILED(a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(MFEnumDeviceSources(a.Get(), &devs, &n)))
        return name;
    for (UINT32 i = 0; i < n; i++) {
        WCHAR* s = nullptr;
        UINT32 len = 0;
        if (name.empty() && SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &s, &len))) {
            bool same = _wcsicmp(s, link.c_str()) == 0;
            CoTaskMemFree(s);
            if (same && SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &s, &len))) {
                name = narrow(s);
                CoTaskMemFree(s);
            }
        }
        devs[i]->Release();
    }
    CoTaskMemFree(devs);
    return name;
}

std::vector<wsmbus_cam_format> native_formats(IMFMediaSource* src) {
    std::vector<wsmbus_cam_format> out;
    ComPtr<IMFSourceReader> rd;
    if (FAILED(MFCreateSourceReaderFromMediaSource(src, nullptr, &rd))) return out;
    for (const auto& n : native_types(rd.Get())) {
        uint32_t fc = n.fourcc == WSMBUS_FMT_MJPG ? WSMBUS_FMT_NV12 : n.fourcc;   // decoded by the source reader
        wsmbus_cam_format f{fc, n.width, n.height, n.fps_num, n.fps_den};
        if (!valid_format(f)) continue;
        bool dup = false;
        for (const auto& o : out) dup |= same_format(o, f);
        if (!dup) out.push_back(f);
    }
    return out;
}

} // namespace

bool camera_consent_denied() {
    auto read = [](const std::wstring& sub) -> std::string {
        wchar_t buf[64] = {};
        DWORD size = sizeof(buf);
        std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\webcam" + sub;
        if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
        return narrow(buf);
    };
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring keyname = exe;
    for (auto& ch : keyname) if (ch == L'\\' || ch == L'/') ch = L'#';
    using namespace wsm::runtime::audio;   // the same Allow/Deny rules as the microphone
    return combine(parse_consent(read(L"")), parse_consent(read(L"\\NonPackaged\\" + keyname))) == Consent::Denied;
}

std::vector<CameraInfo> list_cameras() {
    MfInit mf;
    std::vector<CameraInfo> out;
    ComPtr<IMFAttributes> a;
    if (FAILED(MFCreateAttributes(&a, 1)) ||
        FAILED(a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)))
        return out;
    IMFActivate** devs = nullptr;
    UINT32 n = 0;
    if (FAILED(MFEnumDeviceSources(a.Get(), &devs, &n))) return out;
    for (UINT32 i = 0; i < n; i++) {
        CameraInfo c;
        WCHAR* s = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &s, &len))) { c.name = narrow(s); CoTaskMemFree(s); }
        if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &s, &len))) {
            c.symbolic_link = s;
            CoTaskMemFree(s);
        }
        // Formats need the source opened briefly (no frames are read: the camera light may blink once). Done once at
        // announce time and cached by the caller.
        if (!camera_consent_denied()) {
            ComPtr<IMFMediaSource> src;
            if (SUCCEEDED(devs[i]->ActivateObject(IID_PPV_ARGS(&src)))) {
                c.formats = native_formats(src.Get());
                src->Shutdown();
            }
            devs[i]->ShutdownObject();
        }
        devs[i]->Release();
        out.push_back(std::move(c));
    }
    CoTaskMemFree(devs);
    return out;
}

struct CameraChannelRunner::Impl {
    std::wstring link;
    wsmbus_cam_open params{};
    bus::Ring* to_mac = nullptr;
    bus::Ring* from_mac = nullptr;
    std::function<void()> notify;
    std::thread th;
    std::atomic<bool> quit{false};
    mutable std::mutex mu;
    FrameSender sender;
    std::vector<uint8_t> packed;

    void send_state(uint32_t st) {
        to_mac->write(WSMBUS_CAM_STATE, 0, 0, 0, bus::as_bytes(st));
        if (to_mac->take_consumer_wake()) notify();
    }

    // Mac -> host control: returns +1 start, 0 stop, -1 nothing new
    int poll_ctrl() {
        int r = -1;
        bus::Frame f;
        while (from_mac->peek(f) == 1) {
            if (f.hdr.type == WSMBUS_CAM_CTRL && f.hdr.len >= 4) {
                uint32_t v;
                std::memcpy(&v, f.payload, 4);
                r = v ? 1 : 0;
            }
            from_mac->consume();
        }
        return r;
    }

    ComPtr<IMFSourceReader> open_reader(ComPtr<IMFMediaSource>& src, HRESULT& hr) {
        src = open_source(link, &hr);
        if (!src) return nullptr;
        ComPtr<IMFAttributes> ra;
        ComPtr<IMFSourceReader> rd;
        hr = MFCreateAttributes(&ra, 1);
        if (SUCCEEDED(hr)) hr = ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);   // MJPEG decode, conversion
        if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(src.Get(), ra.Get(), &rd);
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(hr)) hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, params.format.fourcc == WSMBUS_FMT_YUY2 ? MFVideoFormat_YUY2 : MFVideoFormat_NV12);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, params.format.width, params.format.height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, params.format.fps_num, params.format.fps_den);
        if (SUCCEEDED(hr)) hr = rd->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, t.Get());
        if (FAILED(hr)) {
            src->Shutdown();
            src.Reset();
            return nullptr;
        }
        return rd;
    }

    // One sample -> one bus image. Returns false when the device failed.
    bool deliver(IMFSample* sample, LONGLONG ts) {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return true;
        const uint32_t w = params.format.width, h = params.format.height;
        BYTE* p = nullptr;
        LONG pitch = 0;
        ComPtr<IMF2DBuffer> b2;
        bool locked2d = SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch));
        DWORD cur = 0;
        if (!locked2d) {
            if (FAILED(buf->Lock(&p, nullptr, &cur))) return true;
            pitch = static_cast<LONG>(params.format.fourcc == WSMBUS_FMT_YUY2 ? 2 * w : w);
        }
        wsmbus_cam_frame hdr{params.format.fourcc, params.format.width, params.format.height, 0, 0,
                             static_cast<uint64_t>(ts) * 100};   // MF capture times are QPC-based, 100 ns units
        if (pitch > 0) {
            if (params.format.fourcc == WSMBUS_FMT_NV12) {
                pack_nv12(p, static_cast<uint32_t>(pitch), p + static_cast<size_t>(pitch) * h, static_cast<uint32_t>(pitch), w, h, packed);
                hdr.stride = w;
            } else {
                packed.resize(size_t{2} * w * h);
                for (uint32_t r = 0; r < h; r++) std::memcpy(packed.data() + size_t{r} * 2 * w, p + static_cast<size_t>(pitch) * r, 2 * w);
                hdr.stride = 2 * w;
            }
            hdr.bytes = static_cast<uint32_t>(packed.size());
            std::lock_guard<std::mutex> lk(mu);
            if (sender.send(*to_mac, hdr, packed) == 0 && to_mac->take_consumer_wake()) notify();
        }   // negative pitch (bottom-up) does not occur for YUV formats
        if (locked2d) b2->Unlock2D();
        else buf->Unlock();
        return true;
    }

    void run() {
        MfInit mf;
        bool streaming = false;
        ComPtr<IMFMediaSource> src;
        ComPtr<IMFSourceReader> rd;
        while (!quit) {
            int c = poll_ctrl();
            if (c == 1 && !streaming) {
                HRESULT hr = S_OK;
                if (camera_consent_denied()) {
                    send_state(2);
                } else if ((rd = open_reader(src, hr))) {
                    streaming = true;
                    send_state(1);
                } else {
                    send_state(2);   // consent (E_ACCESSDENIED), in use by another app, or unplugged
                }
            } else if (c == 0 && streaming) {
                rd.Reset();
                if (src) src->Shutdown();
                src.Reset();
                streaming = false;
                send_state(0);
            }
            if (!streaming) {
                Sleep(50);
                continue;
            }
            DWORD stream = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = rd->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &stream, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
                rd.Reset();
                if (src) src->Shutdown();
                src.Reset();
                streaming = false;
                send_state(2);   // the Mac shows its "camera unavailable" state; a new start retries
                continue;
            }
            if (sample) deliver(sample.Get(), ts);
        }
        rd.Reset();
        if (src) src->Shutdown();
    }
};

CameraChannelRunner::CameraChannelRunner(std::wstring symbolic_link, const wsmbus_cam_open& params, bus::Ring* to_mac,
                                         bus::Ring* from_mac, std::function<void()> notify)
    : impl_(std::make_unique<Impl>()) {
    impl_->link = std::move(symbolic_link);
    impl_->params = params;
    impl_->to_mac = to_mac;
    impl_->from_mac = from_mac;
    impl_->notify = std::move(notify);
    impl_->sender = FrameSender(params.max_fragment);
}

CameraChannelRunner::~CameraChannelRunner() { stop(); }

int32_t CameraChannelRunner::start() {
    const auto& f = impl_->params.format;
    if (!impl_->to_mac || !impl_->from_mac) return WSMBUS_E_INVAL;
    if (!valid_format(f) || f.fourcc == WSMBUS_FMT_MJPG) return WSMBUS_E_INVAL;   // the bus carries raw images
    uint64_t need = raw_frame_bytes(f.fourcc, f.width, f.height, min_stride(f.fourcc, f.width));
    // The ring was just reset by OPEN: free_bytes() is its whole capacity. It must hold one image plus slack.
    if (need + (64u << 10) > impl_->to_mac->free_bytes()) return WSMBUS_E_TOOBIG;
    impl_->th = std::thread([this] { impl_->run(); });
    return 0;
}

void CameraChannelRunner::stop() {
    impl_->quit = true;
    if (impl_->th.joinable()) impl_->th.join();
}

SendStats CameraChannelRunner::stats() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->sender.stats();
}

// ---- UVC route ----

struct UvcFeeder::Impl {
    std::wstring link;
    std::string vm;
    bool bulk = false;
    UvcOffer offer;
    HANDLE section = nullptr;
    void* view = nullptr;
    std::unique_ptr<UvcMailboxWriter> mb;
    std::thread th;
    std::atomic<bool> quit{false};
    std::atomic<uint64_t> images{0};
    std::atomic<uint32_t> alive_seen{0};
    std::atomic<ULONGLONG> alive_at{0};
    std::vector<uint8_t> packed;

    // Format `fmt` (1-based) on a source reader: native MJPEG passed through, or YUY2 (converted by MF if needed).
    ComPtr<IMFSourceReader> open_reader(uint32_t fmt, ComPtr<IMFMediaSource>& src, HRESULT& hr) {
        const wsmuvc_format& f = offer.formats[fmt - 1];
        const NativeType& n = offer.source[fmt - 1];
        src = open_source(link, &hr);
        if (!src) return nullptr;
        ComPtr<IMFAttributes> ra;
        ComPtr<IMFSourceReader> rd;
        ComPtr<IMFMediaType> t;
        hr = MFCreateAttributes(&ra, 1);
        if (SUCCEEDED(hr) && f.fourcc == WSMUVC_FMT_YUY2) hr = ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(src.Get(), ra.Get(), &rd);
        if (SUCCEEDED(hr)) hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, f.fourcc == WSMUVC_FMT_MJPG ? MFVideoFormat_MJPG : MFVideoFormat_YUY2);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, f.width, f.height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, n.fps_num, n.fps_den);
        if (SUCCEEDED(hr)) hr = rd->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, t.Get());
        if (FAILED(hr)) {
            src->Shutdown();
            src.Reset();
            return nullptr;
        }
        return rd;
    }

    void deliver(uint32_t fmt, IMFSample* sample, LONGLONG ts) {
        const wsmuvc_format& f = offer.formats[fmt - 1];
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return;
        const uint64_t when = static_cast<uint64_t>(ts) * 100;
        if (f.fourcc == WSMUVC_FMT_MJPG) {
            BYTE* p = nullptr;
            DWORD cur = 0;
            if (FAILED(buf->Lock(&p, nullptr, &cur))) return;
            std::span<const uint8_t> img(p, cur);
            if (mjpeg_frame_ok(img, f) && mb->write(fmt, img, when)) images++;
            buf->Unlock();
            return;
        }
        BYTE* p = nullptr;
        LONG pitch = 0;
        ComPtr<IMF2DBuffer> b2;
        bool locked2d = SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch));
        DWORD cur = 0;
        if (!locked2d) {
            if (FAILED(buf->Lock(&p, nullptr, &cur))) return;
            pitch = static_cast<LONG>(2u * f.width);
            if (cur < 2u * f.width * f.height) {
                buf->Unlock();
                return;
            }
        }
        if (pitch >= static_cast<LONG>(2u * f.width)) {
            packed.resize(size_t{2} * f.width * f.height);
            for (uint32_t r = 0; r < f.height; r++)
                std::memcpy(packed.data() + size_t{r} * 2 * f.width, p + static_cast<size_t>(pitch) * r, size_t{2} * f.width);
            if (mb->write(fmt, packed, when)) images++;
        }
        if (locked2d) b2->Unlock2D();
        else buf->Unlock();
    }

    void watch_alive() {
        uint32_t a = mb->reader_alive();
        if (a != alive_seen.exchange(a)) alive_at = GetTickCount64();
    }

    void wait_while(uint32_t want) {
        for (int i = 0; i < 50 && !quit && mb->want_format() == want; i++) {
            watch_alive();
            Sleep(100);
        }
    }

    void run() {
        MfInit mf;
        uint32_t cur = 0;
        ComPtr<IMFMediaSource> src;
        ComPtr<IMFSourceReader> rd;
        auto close = [&] {
            rd.Reset();
            if (src) src->Shutdown();
            src.Reset();
        };
        while (!quit) {
            watch_alive();
            uint32_t want = mb->want_format();
            if (want != cur) {
                close();
                cur = want;
                mb->set_state(0);
                if (cur) {
                    HRESULT hr = S_OK;
                    if (camera_consent_denied() || !(rd = open_reader(cur, src, hr))) {
                        mb->set_state(2);   // consent, in use by another app, or unplugged: the Mac sees no images
                        cur = 0;            // retried when the Mac restarts the stream, or after 5 s
                        wait_while(want);
                        continue;
                    }
                    mb->set_state(1);
                }
            }
            if (!cur) {
                Sleep(20);
                continue;
            }
            DWORD stream = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = rd->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &stream, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
                close();
                mb->set_state(2);
                wait_while(cur);   // the Mac restarts the stream (or 5 s pass: the camera may be back)
                cur = 0;
                continue;
            }
            if (sample) deliver(cur, sample.Get(), ts);
        }
        close();
        mb->set_state(0);
    }
};

UvcFeeder::UvcFeeder(std::wstring symbolic_link, std::string vm_name, bool bulk) : impl_(std::make_unique<Impl>()) {
    impl_->link = std::move(symbolic_link);
    impl_->vm = std::move(vm_name);
    impl_->bulk = bulk;
}

UvcFeeder::~UvcFeeder() {
    stop();
    impl_->mb.reset();
    if (impl_->view) UnmapViewOfFile(impl_->view);
    if (impl_->section) CloseHandle(impl_->section);
}

int32_t UvcFeeder::create() {
    Impl& m = *impl_;
    if (m.vm.empty() || m.vm.size() > 64) return WSMBUS_E_INVAL;
    for (char c : m.vm)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return WSMBUS_E_INVAL;
    if (camera_consent_denied()) return WSMBUS_E_PERM;
    std::string model;
    {
        MfInit mf;
        HRESULT hr = S_OK;
        ComPtr<IMFMediaSource> src = open_source(m.link, &hr);
        if (!src) return hr == E_ACCESSDENIED ? WSMBUS_E_PERM : WSMBUS_E_NOENT;
        ComPtr<IMFSourceReader> rd;
        if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(src.Get(), nullptr, &rd))) {
            auto types = native_types(rd.Get());
            m.offer = uvc_offer(types, m.bulk);
        }
        rd.Reset();
        src->Shutdown();
        model = camera_name(m.link);
    }
    if (m.offer.formats.empty()) return WSMBUS_E_INVAL;
    const uint64_t size = UvcMailboxWriter::bytes_needed(m.offer.slot_bytes);
    std::wstring name = L"Local\\WSM.Uvc." + std::wstring(m.vm.begin(), m.vm.end()) + L".shm";
    m.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                   static_cast<DWORD>(size), name.c_str());
    if (!m.section) return WSMBUS_E_IO;
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    m.view = MapViewOfFile(m.section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    MEMORY_BASIC_INFORMATION mi{};
    if (!m.view || !VirtualQuery(m.view, &mi, sizeof(mi)) || mi.RegionSize < size) return WSMBUS_E_IO;
    if (existed) {
        // wsmd restarted while the VM kept running: reuse the mailbox if it still describes the same offer (the Mac
        // already has these descriptors); never rewrite it under a live QEMU.
        const auto* h = static_cast<const wsmuvc_hdr*>(m.view);
        if (h->magic != WSMUVC_MAGIC || h->version != WSMUVC_VERSION || h->slot_bytes != m.offer.slot_bytes ||
            h->nformats != m.offer.formats.size() ||
            std::memcmp(h->formats, m.offer.formats.data(), m.offer.formats.size() * sizeof(wsmuvc_format)) != 0)
            return WSMBUS_E_BUSY;
        m.mb = std::make_unique<UvcMailboxWriter>(UvcMailboxWriter::attach(m.view));
    } else {
        m.mb = std::make_unique<UvcMailboxWriter>(m.view, m.offer, model);
    }
    return 0;
}

void UvcFeeder::start() {
    if (!impl_->mb || impl_->th.joinable()) return;
    impl_->quit = false;
    impl_->th = std::thread([this] { impl_->run(); });
}

void UvcFeeder::stop() {
    impl_->quit = true;
    if (impl_->th.joinable()) impl_->th.join();
}

const UvcOffer& UvcFeeder::offer() const { return impl_->offer; }
uint64_t UvcFeeder::images() const { return impl_->images; }
bool UvcFeeder::qemu_alive() const {
    ULONGLONG at = impl_->alive_at;
    return at && GetTickCount64() - at < 3000;
}

} // namespace wsm::devices::camera
