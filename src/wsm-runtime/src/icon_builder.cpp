#include "wsm/icon_builder.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

#include <windows.h>
#include <objidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace wsm::runtime {
namespace {

using Microsoft::WRL::ComPtr;

// sRGB <-> linear lookup, built once.
struct Tables {
    float to_linear[256];
    Tables() {
        for (int i = 0; i < 256; ++i) {
            double c = i / 255.0;
            to_linear[i] = static_cast<float>(c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4));
        }
    }
};
const Tables& tables() { static const Tables t; return t; }

uint8_t from_linear(float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    double c = v <= 0.0031308f ? v * 12.92 : 1.055 * std::pow(static_cast<double>(v), 1.0 / 2.4) - 0.055;
    return static_cast<uint8_t>(std::lround(std::clamp(c, 0.0, 1.0) * 255.0));
}

// Premultiplied linear RGBA floats.
struct FImage {
    int w = 0, h = 0;
    std::vector<float> px;   // 4 per pixel: r g b a, r g b already multiplied by a
    float* at(int x, int y) { return &px[(static_cast<size_t>(y) * w + x) * 4]; }
    const float* at(int x, int y) const { return &px[(static_cast<size_t>(y) * w + x) * 4]; }
};

FImage to_float(const IconImage& s) {
    const Tables& t = tables();
    FImage f; f.w = s.w; f.h = s.h; f.px.resize(static_cast<size_t>(s.w) * s.h * 4);
    for (size_t i = 0, n = static_cast<size_t>(s.w) * s.h; i < n; ++i) {
        const uint8_t* p = &s.bgra[i * 4];
        float a = p[3] / 255.0f;
        float* o = &f.px[i * 4];
        o[0] = t.to_linear[p[2]] * a; o[1] = t.to_linear[p[1]] * a; o[2] = t.to_linear[p[0]] * a; o[3] = a;
    }
    return f;
}

IconImage from_float(const FImage& f) {
    IconImage o; o.w = f.w; o.h = f.h; o.bgra.resize(static_cast<size_t>(f.w) * f.h * 4);
    for (size_t i = 0, n = static_cast<size_t>(f.w) * f.h; i < n; ++i) {
        const float* p = &f.px[i * 4];
        float a = std::clamp(p[3], 0.0f, 1.0f);
        uint8_t* d = &o.bgra[i * 4];
        if (a < 3.0f / 255.0f) { d[0] = d[1] = d[2] = d[3] = 0; continue; }   // ringing noise, invisible
        // Un-premultiply; colour can never exceed alpha, which is what kills halos.
        d[2] = from_linear(std::min(p[0], a) / a);
        d[1] = from_linear(std::min(p[1], a) / a);
        d[0] = from_linear(std::min(p[2], a) / a);
        d[3] = static_cast<uint8_t>(std::lround(a * 255.0f));
    }
    return o;
}

double sinc(double x) {
    if (std::fabs(x) < 1e-9) return 1.0;
    x *= 3.14159265358979323846;
    return std::sin(x) / x;
}
double lanczos3(double x) {
    x = std::fabs(x);
    return x >= 3.0 ? 0.0 : sinc(x) * sinc(x / 3.0);
}

struct Taps { int first = 0; std::vector<float> w; };

// Weights for each destination coordinate: Lanczos-3 stretched by the scale factor when
// shrinking, so every source pixel contributes (area-aware, no aliasing).
std::vector<Taps> make_taps(int src, int dst) {
    std::vector<Taps> out(dst);
    const double scale = static_cast<double>(src) / dst;
    const double fs = std::max(1.0, scale);
    const double radius = 3.0 * fs;
    for (int d = 0; d < dst; ++d) {
        const double center = (d + 0.5) * scale;
        int lo = static_cast<int>(std::floor(center - radius + 0.5));
        int hi = static_cast<int>(std::floor(center + radius + 0.5));
        Taps& t = out[d];
        t.first = lo;
        double sum = 0;
        std::vector<double> w;
        for (int s = lo; s <= hi; ++s) {
            double v = lanczos3((s + 0.5 - center) / fs);
            w.push_back(v);
            sum += v;
        }
        t.w.resize(w.size());
        for (size_t i = 0; i < w.size(); ++i) t.w[i] = static_cast<float>(w[i] / sum);
    }
    return out;
}

// Lanczos/unsharp overshoot can push alpha above 1 or below 0. Clamp it while carrying the colour
// along (rgb/alpha, the straight colour, must not change): clamping alpha alone leaves a tinted rim.
void normalize(float* p) {
    float a = p[3];
    if (a <= 0.0f) { p[0] = p[1] = p[2] = p[3] = 0.0f; return; }
    if (a > 1.0f) { p[0] /= a; p[1] /= a; p[2] /= a; a = 1.0f; }
    for (int c = 0; c < 3; ++c) p[c] = std::clamp(p[c], 0.0f, a);
    p[3] = a;
}

FImage resize_float(const FImage& s, int dw, int dh) {
    const auto tx = make_taps(s.w, dw), ty = make_taps(s.h, dh);
    FImage mid; mid.w = dw; mid.h = s.h; mid.px.assign(static_cast<size_t>(dw) * s.h * 4, 0.0f);
    for (int y = 0; y < s.h; ++y)
        for (int x = 0; x < dw; ++x) {
            float acc[4] = {};
            const Taps& t = tx[x];
            for (size_t i = 0; i < t.w.size(); ++i) {
                int sx = std::clamp(t.first + static_cast<int>(i), 0, s.w - 1);
                const float* p = s.at(sx, y);
                for (int c = 0; c < 4; ++c) acc[c] += p[c] * t.w[i];
            }
            std::memcpy(mid.at(x, y), acc, sizeof(acc));
        }
    FImage out; out.w = dw; out.h = dh; out.px.assign(static_cast<size_t>(dw) * dh * 4, 0.0f);
    for (int y = 0; y < dh; ++y) {
        const Taps& t = ty[y];
        for (int x = 0; x < dw; ++x) {
            float acc[4] = {};
            for (size_t i = 0; i < t.w.size(); ++i) {
                int sy = std::clamp(t.first + static_cast<int>(i), 0, s.h - 1);
                const float* p = mid.at(x, sy);
                for (int c = 0; c < 4; ++c) acc[c] += p[c] * t.w[i];
            }
            normalize(acc);
            std::memcpy(out.at(x, y), acc, sizeof(acc));
        }
    }
    return out;
}

// Mild unsharp mask (3x3 binomial blur) on the premultiplied planes. Lanczos already keeps edges
// sharp; this restores the bite that small sizes lose. Colour is clamped to [0, alpha] after.
void unsharp(FImage& f, float amount) {
    FImage b = f;
    static const float k[3] = {0.25f, 0.5f, 0.25f};
    FImage tmp = f;
    for (int y = 0; y < f.h; ++y)
        for (int x = 0; x < f.w; ++x)
            for (int c = 0; c < 4; ++c) {
                float v = 0;
                for (int i = -1; i <= 1; ++i) v += f.at(std::clamp(x + i, 0, f.w - 1), y)[c] * k[i + 1];
                tmp.at(x, y)[c] = v;
            }
    for (int y = 0; y < f.h; ++y)
        for (int x = 0; x < f.w; ++x)
            for (int c = 0; c < 4; ++c) {
                float v = 0;
                for (int i = -1; i <= 1; ++i) v += tmp.at(x, std::clamp(y + i, 0, f.h - 1))[c] * k[i + 1];
                b.at(x, y)[c] = v;
            }
    for (size_t i = 0, n = static_cast<size_t>(f.w) * f.h; i < n; ++i) {
        float* p = &f.px[i * 4];
        const float* q = &b.px[i * 4];
        // Colour and alpha are sharpened by the same amount, so the straight colour (rgb/alpha) is
        // not skewed at the edge: no dark or bright fringe.
        for (int c = 0; c < 4; ++c) p[c] = p[c] + amount * (p[c] - q[c]);
        normalize(p);
    }
}

IconImage squared(const IconImage& s) {
    if (s.w == s.h) return s;
    int n = std::max(s.w, s.h);
    IconImage o; o.w = o.h = n; o.bgra.assign(static_cast<size_t>(n) * n * 4, 0);
    int ox = (n - s.w) / 2, oy = (n - s.h) / 2;
    for (int y = 0; y < s.h; ++y)
        std::memcpy(&o.bgra[(static_cast<size_t>(y + oy) * n + ox) * 4], &s.bgra[static_cast<size_t>(y) * s.w * 4], static_cast<size_t>(s.w) * 4);
    return o;
}

void put16(std::string& o, uint16_t v) { o += static_cast<char>(v & 0xFF); o += static_cast<char>(v >> 8); }
void put32(std::string& o, uint32_t v) { for (int i = 0; i < 4; ++i) o += static_cast<char>((v >> (8 * i)) & 0xFF); }

// 32-bit DIB for an ICO entry: BITMAPINFOHEADER (height doubled), bottom-up BGRA pixels, then
// a 1-bit AND mask (all zero: alpha decides). Straight alpha, as ICO expects.
std::string make_dib(const IconImage& im) {
    std::string d;
    put32(d, 40); put32(d, im.w); put32(d, im.h * 2);
    put16(d, 1); put16(d, 32); put32(d, 0); put32(d, 0);
    put32(d, 0); put32(d, 0); put32(d, 0); put32(d, 0);
    for (int y = im.h - 1; y >= 0; --y)
        d.append(reinterpret_cast<const char*>(&im.bgra[static_cast<size_t>(y) * im.w * 4]), static_cast<size_t>(im.w) * 4);
    const size_t mask_row = ((static_cast<size_t>(im.w) + 31) / 32) * 4;
    d.append(mask_row * im.h, '\0');
    return d;
}

struct WicInit {
    HRESULT hr;
    WicInit() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~WicInit() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

ComPtr<IWICImagingFactory> wic_factory() {
    ComPtr<IWICImagingFactory> f;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

} // namespace

IconImage resample_icon(const IconImage& src_in, int size) {
    IconImage src = squared(src_in);
    if (src.w <= 0 || size <= 0) return {};
    if (src.w == size) return src;
    FImage f = to_float(src);
    FImage r = resize_float(f, size, size);
    if (size <= 48 && size < src.w) unsharp(r, size <= 24 ? 0.45f : 0.3f);
    return from_float(r);
}

bool decode_png(const std::string& bytes, IconImage& out) {
    WicInit com;
    auto factory = wic_factory();
    if (!factory || bytes.empty()) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())), static_cast<DWORD>(bytes.size())))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv))) return false;
    // 32bppBGRA is straight alpha, which is what we want to hold.
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (!w || !h || w > 8192 || h > 8192) return false;
    out.w = static_cast<int>(w); out.h = static_cast<int>(h);
    out.bgra.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(out.bgra.size()), out.bgra.data()));
}

bool encode_png(const IconImage& img, std::string& out) {
    WicInit com;
    auto factory = wic_factory();
    if (!factory) return false;
    ComPtr<IStream> mem(SHCreateMemStream(nullptr, 0));
    if (!mem) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(mem.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props)) || FAILED(frame->Initialize(props.Get()))) return false;
    frame->SetSize(img.w, img.h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    if (FAILED(frame->WritePixels(img.h, img.w * 4, static_cast<UINT>(img.bgra.size()), const_cast<BYTE*>(img.bgra.data())))) return false;
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;
    STATSTG st{};
    mem->Stat(&st, STATFLAG_NONAME);
    LARGE_INTEGER z{}; mem->Seek(z, STREAM_SEEK_SET, nullptr);
    out.resize(static_cast<size_t>(st.cbSize.QuadPart));
    ULONG got = 0;
    mem->Read(out.data(), static_cast<ULONG>(out.size()), &got);
    return got == out.size();
}

bool build_ico(const IconImage& master, std::string& out) {
    if (master.w < 16 || master.h < 16 || master.bgra.size() < static_cast<size_t>(master.w) * master.h * 4) return false;
    struct Entry { int size; std::string data; };
    std::vector<Entry> entries;
    for (int size : kIcoSizes) {
        // Never invent detail: skip sizes above the master, but always keep the master-sized one
        // when it falls between two sizes.
        if (size > std::max(master.w, master.h) && size != 256) continue;
        IconImage im = resample_icon(master, size);
        std::string data;
        if (size >= kIcoPngFrom) { if (!encode_png(im, data)) return false; }
        else data = make_dib(im);
        entries.push_back({size, std::move(data)});
    }
    out.clear();
    put16(out, 0); put16(out, 1); put16(out, static_cast<uint16_t>(entries.size()));
    uint32_t offset = 6 + 16 * static_cast<uint32_t>(entries.size());
    for (auto& e : entries) {
        out += static_cast<char>(e.size >= 256 ? 0 : e.size);
        out += static_cast<char>(e.size >= 256 ? 0 : e.size);
        out += '\0'; out += '\0';
        put16(out, 1); put16(out, 32);
        put32(out, static_cast<uint32_t>(e.data.size()));
        put32(out, offset);
        offset += static_cast<uint32_t>(e.data.size());
    }
    for (auto& e : entries) out += e.data;
    return true;
}

bool master_png_to_ico(const std::string& png_path, const std::string& ico_path, const std::string& png256_out) {
    namespace fs = std::filesystem;
    std::ifstream in(png_path, std::ios::binary);
    if (!in) return false;
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    IconImage master;
    if (!decode_png(bytes, master)) return false;
    std::string ico;
    if (!build_ico(master, ico)) return false;
    std::error_code ec;
    fs::create_directories(fs::path(ico_path).parent_path(), ec);
    // Write to a temp name and rename so a reader never sees a half-written file.
    const std::string tmp = ico_path + ".tmp";
    { std::ofstream o(tmp, std::ios::binary | std::ios::trunc); o.write(ico.data(), static_cast<std::streamsize>(ico.size())); if (!o) return false; }
    fs::rename(tmp, ico_path, ec);
    if (ec) { fs::remove(ico_path, ec); fs::rename(tmp, ico_path, ec); if (ec) return false; }
    if (!png256_out.empty()) {
        std::string p = ico_best_png(ico, 256);
        if (!p.empty()) { std::ofstream o(png256_out, std::ios::binary | std::ios::trunc); o.write(p.data(), static_cast<std::streamsize>(p.size())); }
    }
    return true;
}

std::vector<int> ico_entry_sizes(const std::string& d) {
    std::vector<int> v;
    if (d.size() < 6) return v;
    uint16_t n; std::memcpy(&n, d.data() + 4, 2);
    for (uint16_t i = 0; i < n && 6 + 16u * (i + 1) <= d.size(); ++i) {
        int w = static_cast<uint8_t>(d[6 + 16 * i]);
        v.push_back(w == 0 ? 256 : w);
    }
    return v;
}

std::string ico_best_png(const std::string& d, int want) {
    if (d.size() < 22) return {};
    uint16_t n; std::memcpy(&n, d.data() + 4, 2);
    int best = -1, best_w = 0;
    uint32_t best_off = 0, best_len = 0;
    for (uint16_t i = 0; i < n && 6 + 16u * (i + 1) <= d.size(); ++i) {
        const char* e = d.data() + 6 + 16 * i;
        int w = static_cast<uint8_t>(e[0]); if (!w) w = 256;
        uint32_t len, off; std::memcpy(&len, e + 8, 4); std::memcpy(&off, e + 12, 4);
        if (off + 8ull > d.size() || len > d.size() - off || std::memcmp(d.data() + off + 1, "PNG", 3) != 0) continue;
        // Prefer the smallest entry that is >= want; otherwise the largest available.
        bool better = best < 0 ||
            (w >= want && (best_w < want || w < best_w)) ||
            (w < want && best_w < want && w > best_w);
        if (better) { best = i; best_w = w; best_off = off; best_len = len; }
    }
    return best < 0 ? std::string{} : d.substr(best_off, best_len);
}

} // namespace wsm::runtime
