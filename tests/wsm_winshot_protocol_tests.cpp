// Frame decoder of the wsm_winshot protocol: whole/partial/control/gone frames, byte-wise delivery
// (partial TCP reads), and rejection of malformed or oversized input. No guest needed.
#include "wsm/winshot_protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace wsm::runtime::winshot;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static void put(std::vector<uint8_t>& v, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    v.insert(v.end(), b, b + n);
}
static void header(std::vector<uint8_t>& v, uint32_t wid, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt, uint32_t seq, uint32_t payload) {
    const uint32_t f[8] = {kMagic, wid, w, h, stride, fmt, seq, payload};
    put(v, f, sizeof f);
}
static std::vector<uint8_t> full(uint32_t wid, uint32_t w, uint32_t h, uint32_t seq, uint8_t fill) {
    std::vector<uint8_t> v;
    header(v, wid, w, h, w * 4, 0, seq, w * h * 4);
    v.insert(v.end(), static_cast<size_t>(w) * h * 4, fill);
    return v;
}
static std::vector<uint8_t> partial(uint32_t wid, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, uint32_t seq, uint8_t fill) {
    std::vector<uint8_t> v;
    header(v, wid, w, h, rw * 4, 2, seq, 16 + rw * rh * 4);
    const uint32_t r[4] = {x, y, rw, rh};
    put(v, r, sizeof r);
    v.insert(v.end(), static_cast<size_t>(rw) * rh * 4, fill);
    return v;
}
static std::vector<uint8_t> control(const std::string& t) {
    std::vector<uint8_t> v;
    header(v, 0, 0, 0, 0, 1, 0, static_cast<uint32_t>(t.size()));
    put(v, t.data(), t.size());
    return v;
}

struct Got { Event::Kind kind; uint32_t wid, width, height, seq, x, y, w, h; std::string text; size_t len; uint8_t first; };

static std::vector<Got> decode(FrameDecoder& d, const std::vector<uint8_t>& bytes, size_t chunk, bool* ok = nullptr) {
    std::vector<Got> out;
    bool good = true;
    for (size_t i = 0; i < bytes.size() && good; i += chunk) {
        const size_t n = std::min(chunk, bytes.size() - i);
        good = d.feed(bytes.data() + i, n, [&](const Event& e) {
            out.push_back({e.kind, e.wid, e.width, e.height, e.seq, e.x, e.y, e.w, e.h, e.text, e.px_len, e.px_len ? e.px[0] : uint8_t{0}});
        });
    }
    if (ok) *ok = good;
    return out;
}

int main() {
    // A realistic sequence, decoded in different chunk sizes (1 byte = worst-case TCP fragmentation).
    std::vector<uint8_t> stream;
    auto add = [&](const std::vector<uint8_t>& f) { stream.insert(stream.end(), f.begin(), f.end()); };
    add(control("HELLO v2 perm=granted backend=cg"));
    add(full(196, 8, 4, 1, 0x11));
    add(partial(196, 8, 4, 0, 2, 8, 2, 2, 0x22));
    add(full(146, 3, 3, 1, 0x33));
    header(stream, 146, 0, 0, 0, 0, 0, 0);               // window gone
    add(control("PONG"));
    for (size_t chunk : {size_t{1}, size_t{7}, size_t{33}, stream.size()}) {
        FrameDecoder d;
        bool ok = false;
        auto g = decode(d, stream, chunk, &ok);
        CHECK(ok);
        CHECK(g.size() == 6);
        if (g.size() == 6) {
            CHECK(g[0].kind == Event::Control && g[0].text == "HELLO v2 perm=granted backend=cg");
            CHECK(g[1].kind == Event::Full && g[1].wid == 196 && g[1].width == 8 && g[1].height == 4 && g[1].len == 128 && g[1].first == 0x11);
            CHECK(g[2].kind == Event::Partial && g[2].y == 2 && g[2].h == 2 && g[2].w == 8 && g[2].len == 64 && g[2].first == 0x22 && g[2].seq == 2);
            CHECK(g[3].kind == Event::Full && g[3].wid == 146 && g[3].len == 36);
            CHECK(g[4].kind == Event::Gone && g[4].wid == 146);
            CHECK(g[5].kind == Event::Control && g[5].text == "PONG");
        }
        CHECK(d.buffered() == 0);
    }

    auto rejects = [&](const std::vector<uint8_t>& bytes, const char* what) {
        FrameDecoder d;
        bool ok = true;
        decode(d, bytes, bytes.size(), &ok);
        if (ok) { std::cerr << "FAIL: accepted " << what << "\n"; ++failures; }
        CHECK(!d.feed(bytes.data(), 1, [](const Event&) {}));    // stays failed
    };
    { auto b = full(1, 2, 2, 1, 0); b[0] ^= 0xFF; rejects(b, "bad magic"); }
    { std::vector<uint8_t> b; header(b, 1, 2, 2, 8, 0, 1, kMaxPayload + 1); rejects(b, "oversize payload"); }
    { std::vector<uint8_t> b; header(b, 1, 100000, 2, 400000, 0, 1, 800000); b.resize(32 + 800000); rejects(b, "huge dimension"); }
    { std::vector<uint8_t> b; header(b, 1, 2, 2, 12, 0, 1, 24); b.resize(32 + 24); rejects(b, "stride != width*4"); }
    { std::vector<uint8_t> b; header(b, 1, 2, 2, 8, 0, 1, 15); b.resize(32 + 15); rejects(b, "payload != stride*height"); }
    { rejects(partial(1, 4, 4, 2, 2, 4, 4, 1, 0), "rect outside window"); }
    { auto b = partial(1, 4, 4, 0, 0, 4, 2, 1, 0); b[32 + 12] = 0; rejects(b, "empty rect height"); }
    { std::vector<uint8_t> b; header(b, 1, 4, 4, 16, 9, 1, 0); rejects(b, "unknown format"); }
    { std::vector<uint8_t> b; header(b, 0, 0, 0, 0, 1, 0, 70000); rejects(b, "oversize control"); }

    // Safari-sized frame (1298x940 = 4,880,480 bytes) split into MTU-sized and odd-sized reads.
    for (size_t chunk : {size_t{1460}, size_t{65536}, size_t{4093}}) {
        std::vector<uint8_t> big = full(146, 1298, 940, 1, 0x5A);
        CHECK(big.size() == 32 + 4880480);
        FrameDecoder d;
        bool ok = false;
        auto g = decode(d, big, chunk, &ok);
        CHECK(ok && g.size() == 1);
        if (g.size() == 1) CHECK(g[0].kind == Event::Full && g[0].width == 1298 && g[0].height == 940 && g[0].len == 4880480 && g[0].first == 0x5A);
        CHECK(d.buffered() == 0);
        // Two big frames back to back followed by a partial, same decoder (buffer reuse).
        std::vector<uint8_t> two = big;
        auto b2 = full(146, 1298, 940, 2, 0x6B); two.insert(two.end(), b2.begin(), b2.end());
        auto p2 = partial(146, 1298, 940, 0, 100, 1298, 50, 3, 0x7C); two.insert(two.end(), p2.begin(), p2.end());
        auto g2 = decode(d, two, chunk, &ok);
        CHECK(ok && g2.size() == 3);
        if (g2.size() == 3) CHECK(g2[1].first == 0x6B && g2[2].kind == Event::Partial && g2[2].len == 1298u * 50 * 4);
    }

    // A frame announced but not delivered must not be reported.
    { auto f = full(5, 4, 4, 1, 0x44); f.pop_back(); FrameDecoder d; bool ok = false; auto g = decode(d, f, 1000, &ok); CHECK(ok && g.empty()); }

    // PLACE: command, replies, the HELLO flag.
    CHECK(place_command(41, 0, 25, 1280, 775) == "PLACE 41 0 25 1280 775");
    CHECK(place_command(41, -20, -3, 10, 10) == "PLACE 41 -20 -3 10 10");
    CHECK(place_command(0, 0, 0, 10, 10).empty());
    CHECK(place_command(41, 0, 0, 0, 10).empty());
    CHECK(place_command(41, 0, 0, 10, 40000).empty());
    CHECK(place_command(41, -40000, 0, 10, 10).empty());
    {
        auto r = parse_place_reply("PLACED 41 0 25 1280 775");
        CHECK(r.kind == PlaceReply::Placed && r.wid == 41 && r.x == 0 && r.y == 25 && r.w == 1280 && r.h == 775);
        r = parse_place_reply("PLACED 41 -8 -2 500 300");
        CHECK(r.kind == PlaceReply::Placed && r.x == -8 && r.y == -2);
        r = parse_place_reply("ERR place 41 not found by accessibility");
        CHECK(r.kind == PlaceReply::Error && r.wid == 41 && r.why == "not found by accessibility");
        CHECK(parse_place_reply("ERR place bad arguments").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 1280").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 1280 775 9").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 1280 775 ").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 0 0 25 1280 775").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 12x0 775").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 99999 775").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 41 0 25 1280 -").kind == PlaceReply::None);
        CHECK(parse_place_reply("PLACED 99999999999 0 25 1280 775").kind == PlaceReply::None);
        CHECK(parse_place_reply("PONG").kind == PlaceReply::None);
        CHECK(parse_place_reply("ERR accessibility: grant Accessibility to wsm_winshot").kind == PlaceReply::None);
    }
    CHECK(hello_ax("HELLO v2 perm=granted backend=cg ax=granted"));
    CHECK(!hello_ax("HELLO v2 perm=granted backend=cg ax=denied"));
    CHECK(!hello_ax("HELLO v2 perm=granted backend=cg"));
    CHECK(!hello_ax("HELLO v2 perm=granted backend=cg ax=grantedish"));
    CHECK(hello_ax("HELLO v3 ax=granted later=1"));

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_winshot frame decoder: whole, partial, control, gone frames, fragmented input and malformed input handled.\n";
    return 0;
}
