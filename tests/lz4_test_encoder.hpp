#pragma once
// A small greedy LZ4 raw-block compressor for tests only (the guest uses Apple's COMPRESSION_LZ4_RAW).
// Produces valid LZ4 block format: last 5 bytes are literals, no match starts in the last 12 bytes.
#include <cstdint>
#include <cstring>
#include <vector>

inline std::vector<uint8_t> lz4_test_compress(const uint8_t* src, size_t n) {
    std::vector<uint8_t> out;
    std::vector<long> table(1u << 16, -1);
    auto rd32 = [&](size_t i) { uint32_t v; std::memcpy(&v, src + i, 4); return v; };
    auto len_ext = [&](size_t v) { while (v >= 255) { out.push_back(255); v -= 255; } out.push_back(static_cast<uint8_t>(v)); };
    auto emit = [&](size_t lit_at, size_t lit, size_t off, size_t ml) {
        const size_t mcode = ml ? ml - 4 : 0;
        out.push_back(static_cast<uint8_t>(((lit >= 15 ? 15 : lit) << 4) | (ml ? (mcode >= 15 ? 15 : mcode) : 0)));
        if (lit >= 15) len_ext(lit - 15);
        out.insert(out.end(), src + lit_at, src + lit_at + lit);
        if (!ml) return;
        out.push_back(static_cast<uint8_t>(off & 255));
        out.push_back(static_cast<uint8_t>(off >> 8));
        if (mcode >= 15) len_ext(mcode - 15);
    };
    size_t anchor = 0, i = 0;
    if (n >= 13) {
        while (i + 12 <= n) {
            const uint32_t h = (rd32(i) * 2654435761u) >> 16;
            const long cand = table[h];
            table[h] = static_cast<long>(i);
            if (cand >= 0 && i - static_cast<size_t>(cand) <= 65535 && rd32(static_cast<size_t>(cand)) == rd32(i)) {
                size_t ml = 4;
                while (i + ml < n - 5 && src[static_cast<size_t>(cand) + ml] == src[i + ml]) ++ml;
                emit(anchor, i - anchor, i - static_cast<size_t>(cand), ml);
                i += ml;
                anchor = i;
                continue;
            }
            ++i;
        }
    }
    emit(anchor, n - anchor, 0, 0);
    return out;
}
