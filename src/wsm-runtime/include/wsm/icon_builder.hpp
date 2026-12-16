// Builds crisp multi-resolution Windows .ico files from a large master PNG (1024 px from macOS).
//
// Windows picks the closest entry for each place it shows an icon (taskbar 24/32, title bar 16/20,
// alt-tab 32/48, Start menu 32/48/64, Explorer 96/128/256, at 100%-200% scale). With a single
// 256 px entry it scales that itself with a cheap filter, which looks soft and jagged. Here every
// size is downscaled once, in linear light on premultiplied alpha, with a Lanczos filter and a
// mild unsharp mask for the small sizes, so edges stay crisp and no dark/bright halo appears
// around the squircle's soft shadow.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime {

// Straight-alpha BGRA, 8 bits per channel, row-major, no padding.
struct IconImage {
    int w = 0, h = 0;
    std::vector<uint8_t> bgra;
};

// Entries written to every .ico. Sizes below kIcoPngFrom are stored as 32-bit DIBs (what every
// Windows shell component reads without fuss); the rest as PNG to keep the file small.
inline constexpr int kIcoSizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
inline constexpr int kIcoPngFrom = 64;

// Downscales (or upscales) to size x size. Square result; a non-square source is centred on a
// transparent square first.
IconImage resample_icon(const IconImage& src, int size);

// PNG <-> IconImage through WIC.
bool decode_png(const std::string& png_bytes, IconImage& out);
bool encode_png(const IconImage& img, std::string& out);

// The .ico file bytes for a master image.
bool build_ico(const IconImage& master, std::string& out);

// master png (any size >= 16) -> multi-resolution .ico. Also writes <ico without extension>.png
// holding the 256 px variant when `png256_out` is non-empty.
bool master_png_to_ico(const std::string& png_path, const std::string& ico_path,
                       const std::string& png256_out = {});

// The PNG entry of an .ico closest to (and not smaller than, when possible) `want` px. Returns
// an empty string if the file has none.
std::string ico_best_png(const std::string& ico_bytes, int want);

// The pixel width stored in each entry of an .ico (0 in the file means 256). For tests and tools.
std::vector<int> ico_entry_sizes(const std::string& ico_bytes);

} // namespace wsm::runtime
