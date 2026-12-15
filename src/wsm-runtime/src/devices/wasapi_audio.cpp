// wasapi_audio.cpp - WASAPI endpoints for the WSM Audio bridges (see include/wsm/devices/audio/wasapi.hpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmreg.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <mutex>

#include "wsm/audio_input.hpp"
#include "wsm/devices/audio/wasapi.hpp"

using Microsoft::WRL::ComPtr;

namespace wsm::devices::audio {
namespace {

// Our sessions share one GUID so the Volume Mixer shows a single "Mac (WSM)" entry that persists its volume.
// Spelled out instead of taken from ksmedia.h / functiondiscoverykeys_devpkey.h so no GUID import library is needed.
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
const GUID kSessionGuid = {0x8b6b2f1e, 0x5d1a, 0x4c55, {0x9a, 0x37, 0x57, 0x53, 0x4d, 0x41, 0x55, 0x44}};

std::string narrow(const wchar_t* w) {
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

struct ComInit {
    bool ok;
    ComInit() : ok(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComInit() { if (ok) CoUninitialize(); }
};

uint64_t qpc_ns() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(f.QuadPart));
}

ComPtr<IMMDevice> find_device(IMMDeviceEnumerator* en, bool capture, const std::wstring& id) {
    ComPtr<IMMDevice> dev;
    if (!id.empty()) {
        if (SUCCEEDED(en->GetDevice(id.c_str(), &dev))) return dev;
        return nullptr;   // the chosen device is gone: do not silently use another microphone
    }
    en->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &dev);
    return dev;
}

int32_t hr_status(HRESULT hr) {
    if (hr == E_ACCESSDENIED) return WSMBUS_E_PERM;
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == E_NOTFOUND) return WSMBUS_E_NOENT;
    return WSMBUS_E_IO;
}

// Volume Mixer changes of our session -> callback (on a COM thread: only stores, the runner thread sends).
class SessionEvents final : public IAudioSessionEvents {
public:
    virtual ~SessionEvents() = default;
    std::atomic<float> volume{1.0f};
    std::atomic<bool> muted{false};
    std::atomic<bool> changed{false};
    std::atomic<bool> disconnected{false};
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --refs_;
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** p) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionEvents)) {
            *p = static_cast<IAudioSessionEvents*>(this);
            AddRef();
            return S_OK;
        }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float v, BOOL m, LPCGUID ctx) override {
        if (ctx && *ctx == kSessionGuid) return S_OK;   // our own change (from the Mac): do not echo it back
        volume = v;
        muted = m != FALSE;
        changed = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override {
        disconnected = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float*, DWORD, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
};

// WASAPI render endpoint as a RenderSink.
class WasapiSink : public RenderSink {
public:
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    UINT32 buffer_frames = 0;
    Format fmt;
    Format format() const override { return fmt; }
    uint32_t writable_frames() override {
        UINT32 pad = 0;
        if (FAILED(client->GetCurrentPadding(&pad))) return 0;
        return buffer_frames > pad ? buffer_frames - pad : 0;
    }
    void write(const float* p, uint32_t frames) override {
        BYTE* buf = nullptr;
        if (frames == 0 || FAILED(render->GetBuffer(frames, &buf))) return;
        memcpy(buf, p, static_cast<size_t>(frames) * fmt.channels * sizeof(float));
        render->ReleaseBuffer(frames, 0);
    }
};

} // namespace

std::vector<EndpointInfo> list_endpoints(bool capture) {
    ComInit com;
    std::vector<EndpointInfo> out;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    std::wstring def_id;
    ComPtr<IMMDevice> def;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &def))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id))) { def_id = id; CoTaskMemFree(id); }
    }
    ComPtr<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        ComPtr<IMMDevice> d;
        if (FAILED(col->Item(i, &d))) continue;
        EndpointInfo e;
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id))) { e.id = id; CoTaskMemFree(id); }
        e.is_default = e.id == def_id;
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kFriendlyName, &pv)) && pv.vt == VT_LPWSTR) e.name = narrow(pv.pwszVal);
            PropVariantClear(&pv);
        }
        ComPtr<IAudioClient> c;
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(c.GetAddressOf()))) &&
            SUCCEEDED(c->GetMixFormat(&mix)) && mix) {
            e.mix.rate = mix->nSamplesPerSec;
            e.mix.channels = mix->nChannels;
            CoTaskMemFree(mix);
        }
        out.push_back(std::move(e));
    }
    return out;
}

bool microphone_consent_denied() {
    auto read = [](const std::wstring& sub) -> std::string {
        wchar_t buf[64] = {};
        DWORD size = sizeof(buf);
        std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone" + sub;
        if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
        return narrow(buf);
    };
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    // the per-program key uses '#' for path separators (runtime::audio::nonpackaged_key)
    std::wstring keyname = exe;
    for (auto& ch : keyname) if (ch == L'\\' || ch == L'/') ch = L'#';
    std::string per = read(L"\\NonPackaged\\" + keyname);
    using namespace wsm::runtime::audio;
    return combine(parse_consent(read(L"")), parse_consent(per)) == Consent::Denied;
}

struct AudioChannelRunner::Impl {
    Direction dir;
    std::wstring endpoint;
    wsmbus_audio_open params;
    bus::Ring* to_mac;
    bus::Ring* from_mac;
    std::function<void()> notify;
    std::thread th;
    std::atomic<bool> quit{false};
    HANDLE ev = nullptr;
    mutable std::mutex stats_mu;
    BridgeStats stats;
    AudioChannelRunner* owner = nullptr;

    // opened on the bus thread in start(), used on the runner thread
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    ComPtr<ISimpleAudioVolume> volume;
    ComPtr<IAudioSessionControl> session;
    SessionEvents* events = nullptr;
    WasapiSink sink;
    Format mix;

    int32_t open() {
        bool cap = dir == Direction::WindowsToMac;
        if (cap && microphone_consent_denied()) return WSMBUS_E_PERM;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (FAILED(hr)) return WSMBUS_E_IO;
        dev = find_device(en.Get(), cap, endpoint);
        if (!dev) return WSMBUS_E_NOENT;
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr)) return hr_status(hr);
        WAVEFORMATEX* m = nullptr;
        if (FAILED(client->GetMixFormat(&m)) || !m) return WSMBUS_E_IO;
        mix.rate = m->nSamplesPerSec;
        mix.channels = m->nChannels;
        CoTaskMemFree(m);
        WAVEFORMATEXTENSIBLE wf{};
        wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wf.Format.nChannels = mix.channels;
        wf.Format.nSamplesPerSec = mix.rate;
        wf.Format.wBitsPerSample = 32;
        wf.Format.nBlockAlign = static_cast<WORD>(4 * mix.channels);
        wf.Format.nAvgBytesPerSec = wf.Format.nBlockAlign * mix.rate;
        wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wf.Samples.wValidBitsPerSample = 32;
        wf.dwChannelMask = mix.channels == 1 ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
        wf.SubFormat = kSubtypeFloat;
        // 20 ms device buffer; the bridge keeps its own target (params.target_frames) on top
        const REFERENCE_TIME buf = 200000;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                buf, 0, &wf.Format, &kSessionGuid);
        if (FAILED(hr)) return hr_status(hr);
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev || FAILED(client->SetEventHandle(ev))) return WSMBUS_E_IO;
        if (cap) {
            if (FAILED(client->GetService(IID_PPV_ARGS(&capture)))) return WSMBUS_E_IO;
        } else {
            if (FAILED(client->GetService(IID_PPV_ARGS(&sink.render)))) return WSMBUS_E_IO;
            sink.client = client;
            client->GetBufferSize(&sink.buffer_frames);
            sink.fmt = mix;
            if (SUCCEEDED(client->GetService(IID_PPV_ARGS(&session)))) {
                session->SetDisplayName(L"Mac (WSM)", &kSessionGuid);
                events = new SessionEvents();
                session->RegisterAudioSessionNotification(events);
            }
            client->GetService(IID_PPV_ARGS(&volume));
        }
        hr = client->Start();
        return FAILED(hr) ? hr_status(hr) : 0;
    }

    void close() {
        if (client) client->Stop();
        if (session && events) session->UnregisterAudioSessionNotification(events);
        if (events) { events->Release(); events = nullptr; }
        session.Reset();
        volume.Reset();
        capture.Reset();
        sink.render.Reset();
        sink.client.Reset();
        client.Reset();
        dev.Reset();
        en.Reset();
        // ev is closed by the owner after join(): stop() may SetEvent it concurrently
    }

    void fail(int32_t reason) {
        if (owner && owner->on_failed) owner->on_failed(reason);
    }

    void run_out() {
        AudioOutBridge br(params, mix);
        br.on_mac_volume = [&](float v, bool m) {
            if (volume) {
                volume->SetMasterVolume(v, &kSessionGuid);   // tagged: SessionEvents ignores its own echo
                volume->SetMute(m ? TRUE : FALSE, &kSessionGuid);
            }
        };
        const uint64_t t0 = qpc_ns();
        while (!quit) {
            if (WaitForSingleObject(ev, 200) != WAIT_OBJECT_0 && quit) break;
            double now = static_cast<double>(qpc_ns() - t0) / 1e9;
            br.pump(*from_mac, to_mac, sink, now);
            if (events && events->changed.exchange(false)) br.send_volume(*to_mac, events->volume, events->muted);
            if (events && events->disconnected) { fail(WSMBUS_CLOSE_DEVICE_GONE); break; }
            if (to_mac && to_mac->take_consumer_wake()) notify();
            if (from_mac->take_producer_wake()) notify();
            std::lock_guard<std::mutex> lk(stats_mu);
            stats = br.stats();
        }
    }

    void run_in() {
        AudioInBridge br(params, mix);
        const uint64_t t0 = qpc_ns();
        std::vector<float> silence;
        LARGE_INTEGER qf;
        QueryPerformanceFrequency(&qf);
        while (!quit) {
            if (WaitForSingleObject(ev, 200) != WAIT_OBJECT_0 && quit) break;
            br.poll_control(*from_mac);
            UINT32 packet = 0;
            HRESULT hr;
            while (SUCCEEDED(hr = capture->GetNextPacketSize(&packet)) && packet > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 qpc = 0;
                if (FAILED(hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc))) break;
                const float* p = reinterpret_cast<const float*>(data);
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    silence.assign(static_cast<size_t>(frames) * mix.channels, 0.0f);
                    p = silence.data();
                }
                // qpc is in 100 ns units of the QPC timebase
                uint64_t ts = qpc ? qpc * 100 : qpc_ns();
                br.push_capture(p, frames, *to_mac, static_cast<double>(qpc_ns() - t0) / 1e9, ts);
                capture->ReleaseBuffer(frames);
            }
            if (FAILED(hr)) {
                fail(hr == E_ACCESSDENIED ? WSMBUS_CLOSE_NORMAL : WSMBUS_CLOSE_DEVICE_GONE);
                break;
            }
            if (to_mac->take_consumer_wake()) notify();
            std::lock_guard<std::mutex> lk(stats_mu);
            stats = br.stats();
        }
    }
};

AudioChannelRunner::AudioChannelRunner(Direction dir, std::wstring endpoint_id, const wsmbus_audio_open& params, bus::Ring* to_mac,
                                       bus::Ring* from_mac, std::function<void()> notify)
    : impl_(std::make_unique<Impl>()) {
    impl_->dir = dir;
    impl_->endpoint = std::move(endpoint_id);
    impl_->params = params;
    impl_->to_mac = to_mac;
    impl_->from_mac = from_mac;
    impl_->notify = std::move(notify);
    impl_->owner = this;
}

AudioChannelRunner::~AudioChannelRunner() { stop(); }

int32_t AudioChannelRunner::start() {
    int32_t v = validate_open(impl_->params);
    if (v) return v;
    if (!impl_->to_mac || !impl_->from_mac) return WSMBUS_E_INVAL;
    // WASAPI objects are free-threaded in the MTA: open on the runner thread itself and report the result back.
    std::atomic<int> state{0};
    std::atomic<int32_t> result{WSMBUS_E_IO};
    impl_->th = std::thread([this, &state, &result] {
        ComInit com;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        int32_t r = impl_->open();
        result = r;
        state = 1;
        state.notify_all();
        if (r == 0) {
            if (impl_->dir == Direction::MacToWindows) impl_->run_out();
            else impl_->run_in();
        }
        impl_->close();
    });
    state.wait(0);
    int32_t r = result;
    if (r != 0) stop();
    return r;
}

void AudioChannelRunner::stop() {
    impl_->quit = true;
    if (impl_->ev) SetEvent(impl_->ev);
    if (impl_->th.joinable()) impl_->th.join();
    if (impl_->ev) { CloseHandle(impl_->ev); impl_->ev = nullptr; }
}

BridgeStats AudioChannelRunner::stats() const {
    std::lock_guard<std::mutex> lk(impl_->stats_mu);
    return impl_->stats;
}

} // namespace wsm::devices::audio
