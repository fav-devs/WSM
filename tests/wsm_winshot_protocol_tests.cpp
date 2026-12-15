// Frame decoder of the wsm_winshot protocol: whole/partial/control/gone frames, byte-wise delivery
// (partial TCP reads), and rejection of malformed or oversized input. No guest needed.
#include "wsm/winshot_protocol.hpp"
#include "lz4_test_encoder.hpp"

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
    // ---- LZ4 (formats 3 and 4, PROTO 3)
    {
        // A window-like picture: flat bars, a gradient, some noise (text).
        const uint32_t w = 300, h = 200;
        std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
        uint32_t rnd = 12345;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
                p[0] = y < 30 ? 230 : static_cast<uint8_t>(x); p[1] = y < 30 ? 230 : 240; p[2] = y < 30 ? 230 : 250; p[3] = 255;
                if (y > 60 && y < 80 && x > 20 && x < 200) { rnd = rnd * 1103515245u + 12345u; p[1] = static_cast<uint8_t>(rnd >> 24); }
            }
        const auto z = lz4_test_compress(px.data(), px.size());
        CHECK(z.size() < px.size() / 3);
        std::vector<uint8_t> back(px.size());
        CHECK(lz4_decode_block(z.data(), z.size(), back.data(), back.size()) && back == px);
        CHECK(!lz4_decode_block(z.data(), z.size(), back.data(), back.size() - 1));          // wrong size: refused
        CHECK(!lz4_decode_block(z.data(), z.size() - 3, back.data(), back.size()));          // truncated
        std::vector<uint8_t> bad = z;
        for (size_t i = 0; i < bad.size(); ++i) if (i % 7 == 3) bad[i] ^= 0x5a;             // garbage never overruns
        (void)lz4_decode_block(bad.data(), bad.size(), back.data(), back.size());
        // empty and tiny inputs
        const uint8_t one[1] = {7};
        auto z1 = lz4_test_compress(one, 1);
        uint8_t o1[1] = {0};
        CHECK(lz4_decode_block(z1.data(), z1.size(), o1, 1) && o1[0] == 7);
        // A back-reference before the start is refused.
        const uint8_t evil[] = {0x04, 'a', 0x05, 0x00};   // 0 literals... offset 5 with 1 byte of output: invalid
        uint8_t o8[8];
        CHECK(!lz4_decode_block(evil, sizeof evil, o8, sizeof o8));

        // Format 3: a whole frame, delivered byte by byte.
        std::vector<uint8_t> v;
        header(v, 9, w, h, w * 4, 3, 1, static_cast<uint32_t>(4 + z.size()));
        const uint32_t raw = w * h * 4;
        put(v, &raw, 4);
        put(v, z.data(), z.size());
        FrameDecoder d;
        int got = 0; bool same = false, compressed = false; size_t wire = 0;
        for (uint8_t b : v)
            CHECK(d.feed(&b, 1, [&](const Event& e) {
                ++got; same = e.kind == Event::Full && e.px_len == px.size() && std::memcmp(e.px, px.data(), px.size()) == 0;
                compressed = e.compressed; wire = e.wire_len;
            }));
        CHECK(got == 1 && same && compressed && wire == 4 + z.size());

        // Format 4: a partial frame (rows 60..79).
        const uint32_t ry = 60, rh = 20;
        const auto zp = lz4_test_compress(&px[static_cast<size_t>(ry) * w * 4], static_cast<size_t>(rh) * w * 4);
        std::vector<uint8_t> p4;
        header(p4, 9, w, h, w * 4, 4, 2, static_cast<uint32_t>(20 + zp.size()));
        const uint32_t r5[5] = {0, ry, w, rh, rh * w * 4};
        put(p4, r5, sizeof r5);
        put(p4, zp.data(), zp.size());
        got = 0; same = false;
        CHECK(d.feed(p4.data(), p4.size(), [&](const Event& e) {
            ++got;
            same = e.kind == Event::Partial && e.y == ry && e.h == rh && e.px_len == static_cast<size_t>(rh) * w * 4 &&
                   std::memcmp(e.px, &px[static_cast<size_t>(ry) * w * 4], e.px_len) == 0;
        }));
        CHECK(got == 1 && same);

        // Inconsistent raw size, and corrupt data: the connection is dropped.
        std::vector<uint8_t> b3;
        header(b3, 9, w, h, w * 4, 3, 3, static_cast<uint32_t>(4 + z.size()));
        const uint32_t wrong = raw - 4;
        put(b3, &wrong, 4);
        put(b3, z.data(), z.size());
        FrameDecoder d2;
        CHECK(!d2.feed(b3.data(), b3.size(), [](const Event&) {}));
        std::vector<uint8_t> b4;
        header(b4, 9, w, h, w * 4, 3, 3, static_cast<uint32_t>(4 + 5));
        put(b4, &raw, 4);
        const uint8_t junk[5] = {0xff, 0xff, 0xff, 0xff, 0xff};
        put(b4, junk, 5);
        FrameDecoder d3;
        CHECK(!d3.feed(b4.data(), b4.size(), [](const Event&) {}));
        std::vector<uint8_t> b5;
        header(b5, 9, w, h, w * 4, 5, 3, 0);
        FrameDecoder d4;
        CHECK(!d4.feed(b5.data(), b5.size(), [](const Event&) {}));                       // format 5: unknown
    }

    std::cout << "wsm_winshot frame decoder: whole, partial, control, gone frames, fragmented input and malformed input handled.\n";
    return 0;
}
