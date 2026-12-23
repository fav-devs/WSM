#include "wsm/setup_assistant.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace wsm::runtime {
namespace {
#include "setup_assistant_templates.inc"
struct Sample {
    SetupAssistantStep step;
    int x0, y0, x1, y1;
    const unsigned char* pixels;
    int click_x, click_y;  // reference screenshot coordinates (960 x 540)
    int ref_w, ref_h;      // native capture resolution of the centered Setup Assistant card
    bool white_card;       // true when the screen shows the solid white 800x600 Setup Assistant card
    template<size_t N>
    constexpr Sample(SetupAssistantStep s, int a, int b, int c, int d,
                     const unsigned char (&p)[N], int x, int y, int rw, int rh, bool wc)
        : step(s), x0(a), y0(b), x1(c), y1(d), pixels(p), click_x(x), click_y(y), ref_w(rw), ref_h(rh), white_card(wc) {
        if (N != static_cast<size_t>((c - a) * (d - b) * 3))
            throw "Setup screen reference size does not match its region";
    }
};
constexpr Sample samples[] = {
    // Match only the globe icon and "Select Your Country or Region" header (y=[23..36)),
    // above the list box so unfocused grey selection bars or scrolled lists still match.
    {SetupAssistantStep::Country,          58,23,102,36, sample_country,           0,0, 1744, 984, true},
    {SetupAssistantStep::Country,          58,23,102,36, sample_country_25g342,    0,0, 1920,1080, true},
    {SetupAssistantStep::Country,          58,23,102,36, sample_country_tahoe_hidpi,0,0, 1744, 984, true},
    // Choose only downloading, never automatic installation, on this exact update screen.
    {SetupAssistantStep::Update,           58,23,104,46, sample_update,         325,414, 1744, 984, true},
    {SetupAssistantStep::Account,          58,24,100,57,sample_account,           335,401, 1920,1080, true},
    {SetupAssistantStep::AccountMenu,      47,63,68,75, sample_account_menu,      335,429, 1920,1080, true},
    {SetupAssistantStep::AccountMenu,      47,63,68,75, sample_account_menu_tahoe,335,429, 1920,1080, true},
    {SetupAssistantStep::AccountConfirm,   67,31,94,60, sample_account_confirm,   509,331, 1920,1080, false},
    {SetupAssistantStep::AccountConfirm,   67,31,94,60, sample_account_confirm_tahoe,509,331, 1920,1080, false},
    // Tahoe age-range screen; Adult is the bottom option in the reference frame.
    {SetupAssistantStep::AgeRange,          42,19,118,88, sample_age_range,          480,382, 1744, 984, true},
    {SetupAssistantStep::AgeRange,          54,23,106,66, sample_age_range_tahoe,    480,379, 1808,1020, true},
    // Current Tahoe Apple Account sign-in screen. Click only Other Sign-In Options;
    // never enter or submit Apple ID credentials. The follow-up menu is handled separately.
    {SetupAssistantStep::AppleAccount,      35,14,72,58, sample_apple_account,     335,402, 1920,1080, true},
    {SetupAssistantStep::AppleAccount,      56,24,96,56, sample_apple_account_inner,335,402, 1920,1080, true},
    // Tahoe Analytics screen (both sharing checkboxes unchecked); click Continue.
    {SetupAssistantStep::Analytics,        56,24,104,56, sample_analytics_tahoe,   637,404, 1920,1080, true},
    {SetupAssistantStep::FileVault,        58,24,100,52,sample_filevault,         566,401, 1920,1080, true},
    {SetupAssistantStep::FileVaultConfirm, 67,34,94,56, sample_filevault_confirm, 510,306, 1920,1080, false},
    {SetupAssistantStep::FileVaultConfirm, 67,34,94,56, sample_filevault_confirm_tahoe, 510,306, 1920,1080, false},
    {SetupAssistantStep::Welcome,          55,30,105,84,sample_welcome,           480,481, 1920,1080, false},
    {SetupAssistantStep::Welcome,          55,36,105,84,sample_welcome_tahoe,     480,477, 1808,1020, false},
    {SetupAssistantStep::WelcomePending,   52,35,108,50,sample_welcome_pending,     0,0, 1920,1080, false},
    // The daylight Tahoe Welcome animation has no Get Started button yet.
    // It is a read-only marker, used only for the bounded first-sign-in recovery.
    {SetupAssistantStep::WelcomePending,   54,36,107,49,sample_welcome_pending_tahoe,0,0, 848,480, false},
};

struct WhiteCardRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool valid = false;
};

// Locate macOS Setup Assistant's centered white 800x600 (or 2x 1600x1200) card in pixel
// coordinates so matching works regardless of display resolution, aspect ratio, DPI scaling,
// or menu-bar centering offsets.
WhiteCardRect detect_white_card(const uint8_t* rgb, int width, int height) {
    if (width < 480 || height < 270) return {};
    auto is_white = [&](int x, int y) {
        const size_t off = (static_cast<size_t>(y) * width + x) * 3;
        return rgb[off] >= 246 && rgb[off + 1] >= 246 && rgb[off + 2] >= 246;
    };
    const int x_start = width / 10;
    const int x_end = width * 9 / 10;
    const int min_run = std::max(3, width / 120);
    std::vector<int> lxs, rxs;
    lxs.reserve(static_cast<size_t>(height / 2));
    rxs.reserve(static_cast<size_t>(height / 2));
    for (int y = height / 10; y < height * 9 / 10; y += 2) {
        int lx = -1, rx = -1;
        for (int x = x_start; x < x_end;) {
            if (is_white(x, y)) {
                const int run_start = x;
                while (x < x_end && is_white(x, y)) ++x;
                if (x - run_start >= min_run) {
                    if (lx < 0) lx = run_start;
                    rx = x - 1;
                }
            } else {
                ++x;
            }
        }
        if (lx >= 0 && rx - lx >= width / 5 && rx - lx <= width * 85 / 100) {
            const int mid = (lx + rx) / 2;
            if (std::abs(mid - width / 2) <= width * 15 / 100) {
                lxs.push_back(lx);
                rxs.push_back(rx);
            }
        }
    }
    if (static_cast<int>(lxs.size()) < height / 12) return {};
    std::sort(lxs.begin(), lxs.end());
    std::sort(rxs.begin(), rxs.end());
    const int cx0 = lxs[lxs.size() / 2];
    const int cx1 = rxs[rxs.size() / 2] + 1;
    const int cw = cx1 - cx0;
    if (cw < 200) return {};
    const int col1 = cx0 + cw / 5;
    const int col2 = cx1 - cw / 5;
    int cy0 = -1, cy1 = -1;
    for (int y = height / 16; y < height * 15 / 16; ++y) {
        if (is_white(col1, y) && is_white(col2, y)) {
            if (cy0 < 0) cy0 = y;
            cy1 = y + 1;
        }
    }
    const int ch = cy1 - cy0;
    if (cy0 < 0 || ch < 150) return {};
    const double aspect = static_cast<double>(cw) / static_cast<double>(ch);
    if (aspect < 1.15 || aspect > 1.65) return {};
    // macOS Tahoe with reduceTransparency=true draws a solid dark-grey (#808080) footer bar across
    // the bottom ~63 pt of the 800x600 Setup Assistant card, shortening the pure-white height from
    // 600 to ~537 (aspect ~1.49 instead of 4:3 = 1.333). Restore the full 4:3 card height from cw
    // so vertical scaling and bottom-row button click coordinates stay pixel-accurate.
    if (aspect > 1.38) {
        const int full_ch = (cw * 3 + 2) / 4;
        if (cy0 + full_ch <= height) cy1 = cy0 + full_ch;
    }
    return {cx0, cy0, cx1, cy1, true};
}
}

bool setup_assistant_card_visible(const uint8_t* rgb, int width, int height) {
    return rgb && detect_white_card(rgb, width, height).valid;
}

// Recovery draws the picker as a fixed 800x600 pt card in the middle of the screen, so every part is
// looked for at its distance from the middle, whatever the resolution or aspect ratio. Measured on
// Tahoe 26.7.4 at 1280x800, 1696x962, 1920x1080 and 2304x1296: the same to the pixel.
RecoveryLanguagePicker find_recovery_language_picker(const uint8_t* rgb, int width, int height) {
    if (!rgb) return {};
    for (const int dpi : {1, 2}) {
        if (width < 800 * dpi || height < 600 * dpi) break;
        // The share of an area's pixels, in points from the middle, that match.
        const auto share = [&](int x0, int y0, int x1, int y1, auto matches) {
            int hit = 0, n = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x, ++n) {
                    const uint8_t* p = rgb + (static_cast<size_t>(height / 2 + y * dpi) * width + width / 2 + x * dpi) * 3;
                    if (matches(p[0], p[1], p[2])) ++hit;
                }
            return static_cast<double>(hit) / n;
        };
        const auto blue = [](int r, int g, int b) { return b > 100 && b > r + 65 && b > g + 40; };
        const auto card = [](int r, int g, int b) { return r < 60 && std::abs(r - g) < 5 && std::abs(g - b) < 5; };
        const auto light = [](int r, int g, int b) { return r > 80 && std::abs(r - g) < 9 && std::abs(g - b) < 9; };
        const double globe = share(-41, -229, 41, -147, blue);
        const double arrow = share(355, 262, 377, 280, light);
        if (globe > 0.25 && globe < 0.65 &&
            share(-128, -66, 110, -50, blue) > 0.8 &&       // the first row, English, is selected
            share(-128, -40, -80, 200, card) > 0.95 &&      // and no other
            share(-390, -229, -140, 280, card) > 0.95 &&    // the card, empty left of the list
            arrow > 0.1 && arrow < 0.6 && share(340, 285, 390, 295, card) > 0.95)
            return {true, (width / 2 + 366 * dpi) * 32767 / width, (height / 2 + 270 * dpi) * 32767 / height};
    }
    return {};
}

// The window is 480 pt wide and centred, but how high it stands depends on the resolution: 193 px to
// the first icon at 1696x962, 312 at 2560x1440. So look at every height for its four 52 pt icons,
// 92 pt apart, between its plain margins.
bool recovery_window_visible(const uint8_t* rgb, int width, int height) {
    if (!rgb) return false;
    for (const int dpi : {1, 2}) {
        if (width < 560 * dpi || height < 450 * dpi) break;
        for (int top = 0; top + 385 * dpi < height; ++top) {
            // The share of an area's pixels, in points from the middle and the first icon's top, that match.
            const auto share = [&](int x0, int y0, int x1, int y1, auto matches) {
                int hit = 0, n = 0;
                for (int y = y0; y < y1; y += 4)
                    for (int x = x0; x < x1; x += 4, ++n) {
                        const uint8_t* p = rgb + (static_cast<size_t>(top + y * dpi) * width + width / 2 + x * dpi) * 3;
                        if (matches(p[0], p[1], p[2])) ++hit;
                    }
                return static_cast<double>(hit) / n;
            };
            const auto plain = [](int r, int g, int b) { return r >= 26 && r <= 34 && std::abs(r - g) < 4 && std::abs(g - b) < 4; };
            const auto row = [](int r, int g, int b) { return r < 60 && std::abs(r - g) < 5 && std::abs(g - b) < 5; };
            const auto icon = [](int r, int g, int b) { return std::max({r, g, b}) > 100; };
            if (share(-236, 0, -222, 380, plain) < 0.95 || share(222, 0, 236, 380, plain) < 0.95) continue;
            bool rows = true;
            for (int i = 0; i < 4 && rows; ++i)
                rows = share(-196, i * 92 + 4, -152, i * 92 + 46, icon) > 0.55 && share(-196, i * 92 + 56, -152, i * 92 + 86, row) > 0.95;
            if (rows) return true;
        }
    }
    return false;
}

SetupAssistantAction recognize_setup_assistant(const uint8_t* rgb, int width, int height) {
    if (!rgb || width < 160 || height < 90) return {};
    constexpr double kMaxError = 1.5;
    auto step_priority = [](SetupAssistantStep step) {
        // A popup leaves the underlying sign-in illustration unchanged. Match the popup
        // before its parent screen, otherwise clicking the parent just toggles the menu.
        return step == SetupAssistantStep::AccountMenu ||
               step == SetupAssistantStep::AccountConfirm ||
               step == SetupAssistantStep::FileVaultConfirm ? 1 : 0;
    };
    SetupAssistantAction best_action{};
    double best_error = std::numeric_limits<double>::max();
    int best_priority = -1;
    auto consider = [&](SetupAssistantStep step, int qx, int qy, double error) {
        if (error > kMaxError) return;
        const int priority = step_priority(step);
        if (priority > best_priority || (priority == best_priority && error < best_error)) {
            best_priority = priority;
            best_error = error;
            best_action = {step, qx, qy};
        }
    };

    // Pass 1: whole-frame proportional 160x90 average (exact match when display matches the
    // template's aspect/scale, plus 160x90 and 960x540 fixtures and HiDPI 2x scaling).
    std::array<uint8_t, 160 * 90 * 3> normalized{};
    for (int y = 0; y < 90; ++y) for (int x = 0; x < 160; ++x) {
        std::array<unsigned int, 3> sum{}; unsigned int count = 0;
        for (int py = y * height / 90; py < (y + 1) * height / 90; ++py)
            for (int px = x * width / 160; px < (x + 1) * width / 160; ++px) {
                const size_t off = (static_cast<size_t>(py) * width + px) * 3;
                for (int c = 0; c < 3; ++c) sum[c] += rgb[off + c];
                ++count;
            }
        for (int c = 0; c < 3; ++c) normalized[(y * 160 + x) * 3 + c] = static_cast<uint8_t>(sum[c] / count);
    }
    for (const auto& sample : samples) {
        // Country is a read-only completion marker. Allow layout translations without
        // loosening the colour threshold or guessing where actionable buttons moved.
        const int shift = sample.step == SetupAssistantStep::Country ? 4 : 0;
        for (int dy = -shift; dy <= shift; ++dy) for (int dx = -shift; dx <= shift; ++dx) {
            if (sample.y0 + dy < 0 || sample.y1 + dy > 90 || sample.x0 + dx < 0 || sample.x1 + dx > 160) continue;
            size_t n = 0; double error = 0;
            for (int y = sample.y0; y < sample.y1; ++y) {
                for (int x = sample.x0; x < sample.x1; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const int delta = normalized[((y + dy) * 160 + x + dx) * 3 + c] - sample.pixels[n++];
                        error += delta < 0 ? -delta : delta;
                    }
                }
            }
            error /= static_cast<double>(n);
            consider(sample.step, sample.click_x * 32767 / 960, sample.click_y * 32767 / 540, error);
        }
    }

    // Build a summed-area table once for O(1) rectangle averaging in Passes 2 & 3.
    // Supports real guest displays up to 4096x4096 without 32-bit overflow (255 * 4096^2 < 2^32).
    if (width >= 640 && height >= 480 && width <= 4096 && height <= 4096) {
        const size_t sw = static_cast<size_t>(width) + 1;
        std::vector<uint32_t> sat(sw * (static_cast<size_t>(height) + 1) * 3, 0);
        for (int y = 0; y < height; ++y) {
            std::array<uint32_t, 3> row_sum{};
            const size_t src_row = static_cast<size_t>(y) * width;
            const size_t cur_row = static_cast<size_t>(y + 1) * sw;
            const size_t prev_row = static_cast<size_t>(y) * sw;
            for (int x = 0; x < width; ++x) {
                const size_t soff = (src_row + x) * 3;
                const size_t coff = (cur_row + x + 1) * 3;
                const size_t poff = (prev_row + x + 1) * 3;
                for (int c = 0; c < 3; ++c) {
                    row_sum[c] += rgb[soff + c];
                    sat[coff + c] = sat[poff + c] + row_sum[c];
                }
            }
        }
        auto rect_avg = [&](int x0, int y0, int x1, int y1, int c) -> int {
            const uint32_t area = static_cast<uint32_t>((x1 - x0) * (y1 - y0));
            const size_t i11 = (static_cast<size_t>(y1) * sw + x1) * 3 + c;
            const size_t i01 = (static_cast<size_t>(y1) * sw + x0) * 3 + c;
            const size_t i10 = (static_cast<size_t>(y0) * sw + x1) * 3 + c;
            const size_t i00 = (static_cast<size_t>(y0) * sw + x0) * 3 + c;
            return static_cast<int>((sat[i11] - sat[i01] - sat[i10] + sat[i00]) / area);
        };

        auto eval_mapped = [&](const Sample& sample, double origin_x, double origin_y,
                               double scale_x, double scale_y, int dx_range, int dy_range) {
            const size_t total_channels = static_cast<size_t>(sample.x1 - sample.x0) * (sample.y1 - sample.y0) * 3;
            const double max_sum = kMaxError * static_cast<double>(total_channels);
            for (int dy_px = -dy_range; dy_px <= dy_range; ++dy_px) {
                const int min_py = static_cast<int>(std::floor(origin_y + sample.y0 * scale_y)) + dy_px;
                const int max_py = static_cast<int>(std::floor(origin_y + sample.y1 * scale_y)) + dy_px;
                if (min_py < 0 || max_py > height) continue;
                for (int dx_px = -dx_range; dx_px <= dx_range; ++dx_px) {
                    const int min_px = static_cast<int>(std::floor(origin_x + sample.x0 * scale_x)) + dx_px;
                    const int max_px = static_cast<int>(std::floor(origin_x + sample.x1 * scale_x)) + dx_px;
                    if (min_px < 0 || max_px > width) continue;
                    size_t n = 0; double error_sum = 0;
                    bool aborted = false;
                    for (int y = sample.y0; y < sample.y1 && !aborted; ++y) {
                        const int py0 = static_cast<int>(std::floor(origin_y + y * scale_y)) + dy_px;
                        const int py1 = std::max(py0 + 1, static_cast<int>(std::floor(origin_y + (y + 1) * scale_y)) + dy_px);
                        if (py1 > height) { aborted = true; break; }
                        for (int x = sample.x0; x < sample.x1; ++x) {
                            const int px0 = static_cast<int>(std::floor(origin_x + x * scale_x)) + dx_px;
                            const int px1 = std::max(px0 + 1, static_cast<int>(std::floor(origin_x + (x + 1) * scale_x)) + dx_px);
                            if (px1 > width) { aborted = true; break; }
                            for (int c = 0; c < 3; ++c) {
                                const int delta = rect_avg(px0, py0, px1, py1, c) - sample.pixels[n++];
                                error_sum += delta < 0 ? -delta : delta;
                            }
                            if (error_sum > max_sum) { aborted = true; break; }
                        }
                    }
                    if (aborted || n != total_channels) continue;
                    const double error = error_sum / static_cast<double>(n);
                    int qx = 0, qy = 0;
                    if (sample.click_x != 0 || sample.click_y != 0) {
                        const double target_x = origin_x + (static_cast<double>(sample.click_x) / 6.0) * scale_x + dx_px;
                        const double target_y = origin_y + (static_cast<double>(sample.click_y) / 6.0) * scale_y + dy_px;
                        if (target_x < 0.0 || target_x >= width || target_y < 0.0 || target_y >= height) continue;
                        qx = std::clamp(static_cast<int>(target_x * 32767.0 / width + 0.5), 0, 32767);
                        qy = std::clamp(static_cast<int>(target_y * 32767.0 / height + 0.5), 0, 32767);
                    }
                    consider(sample.step, qx, qy, error);
                }
            }
        };

        // Pass 2: direct white-card anchored matching. Detects the exact Setup Assistant card
        // rectangle in pixel space and aligns every white-card template to 1-pixel accuracy
        // across any display resolution, aspect ratio (16:9, 16:10, 21:9), or 1x/2x DPI scale.
        const WhiteCardRect card = detect_white_card(rgb, width, height);
        if (card.valid) {
            const double cw = static_cast<double>(card.x1 - card.x0);
            const double ch = static_cast<double>(card.y1 - card.y0);
            const int px_scale = std::max(1, static_cast<int>(std::lround(ch / 600.0)));
            for (const auto& sample : samples) {
                if (!sample.white_card || sample.ref_w <= 0 || sample.ref_h <= 0) continue;
                const double ref_cw = 800.0 / static_cast<double>(sample.ref_w) * 160.0;
                const double ref_ch = 600.0 / static_cast<double>(sample.ref_h) * 90.0;
                const double card_l = 80.0 - ref_cw * 0.5;
                const double card_t = 45.0 - ref_ch * 0.5;
                const double scale_x = cw / ref_cw;
                const double scale_y = ch / ref_ch;
                const double origin_x = static_cast<double>(card.x0) - card_l * scale_x;
                const double origin_y = static_cast<double>(card.y0) - card_t * scale_y;
                const int range = (sample.step == SetupAssistantStep::Country ? 5 : 4) * px_scale;
                eval_mapped(sample, origin_x, origin_y, scale_x, scale_y, range, range);
            }
        }

        // Pass 3: centered native-resolution projection with 1-pixel alignment for dimmed modals
        // (AccountConfirm, FileVaultConfirm), dark Welcome screens, and fallback when card edges
        // are obscured. Also checks 2x HiDPI/Retina scale on high-resolution displays (>= 2400x1400).
        if (width >= 1024 && height >= 640) {
            const int max_dpi = (width >= 2400 && height >= 1400) ? 2 : 1;
            for (int dpi = 1; dpi <= max_dpi; ++dpi) {
                for (const auto& sample : samples) {
                    if (sample.ref_w <= 0 || sample.ref_h <= 0) continue;
                    const int rw = sample.ref_w * dpi;
                    const int rh = sample.ref_h * dpi;
                    if (width == rw && height == rh) continue;
                    const double origin_x = static_cast<double>(width - rw) * 0.5;
                    const double origin_y = static_cast<double>(height - rh) * 0.5;
                    const double scale_x = static_cast<double>(rw) / 160.0;
                    const double scale_y = static_cast<double>(rh) / 90.0;
                    const int dx_range = (sample.step == SetupAssistantStep::Country ? 6 : 2) * dpi;
                    const int dy_range = (sample.step == SetupAssistantStep::Country ? 12 : 6) * dpi;
                    eval_mapped(sample, origin_x, origin_y, scale_x, scale_y, dx_range, dy_range);
                }
            }
        }
        // Pass 4: resolution-independent daylight Lake Tahoe Welcome matcher.
        // The Lake Tahoe wallpaper scales with aspect-fill (cover) while "welcome" and the
        // white "Get Started" pill button stay at fixed 1x/2x point size (~105x35 pt) anchored
        // near bottom-center. Verify BOTH the Lake Tahoe rocks/water backdrop AND the exact
        // "Get Started" pill text so no desktop or normal app can ever trigger a false click.
        if (best_action.step == SetupAssistantStep::Unknown && !card.valid) {
            const double wp_scale = std::max(static_cast<double>(width) / 160.0, static_cast<double>(height) / 90.0);
            const double wp_ox = (static_cast<double>(width) - 160.0 * wp_scale) * 0.5;
            const double wp_oy = (static_cast<double>(height) - 90.0 * wp_scale) * 0.5;
            double wp_err_sum = 0.0;
            size_t wp_n = 0;
            bool wp_ok = true;
            for (int y = 49; y < 72 && wp_ok; ++y) {
                const int py0 = static_cast<int>(std::floor(wp_oy + y * wp_scale));
                const int py1 = std::max(py0 + 1, static_cast<int>(std::floor(wp_oy + (y + 1) * wp_scale)));
                if (py0 < 0 || py1 > height) { wp_ok = false; break; }
                for (int x = 55; x < 105; ++x) {
                    const int px0 = static_cast<int>(std::floor(wp_ox + x * wp_scale));
                    const int px1 = std::max(px0 + 1, static_cast<int>(std::floor(wp_ox + (x + 1) * wp_scale)));
                    if (px0 < 0 || px1 > width) { wp_ok = false; break; }
                    const size_t toff = (static_cast<size_t>(y - 36) * 50 + (x - 55)) * 3;
                    for (int c = 0; c < 3; ++c) {
                        const int delta = rect_avg(px0, py0, px1, py1, c) - sample_welcome_tahoe[toff + c];
                        wp_err_sum += delta < 0 ? -delta : delta;
                        ++wp_n;
                    }
                }
            }
            if (wp_ok && wp_n > 0 && wp_err_sum / static_cast<double>(wp_n) <= 4.5) {
                auto is_bright = [&](int x, int y) {
                    const size_t off = (static_cast<size_t>(y) * width + x) * 3;
                    return rgb[off] >= 230 && rgb[off + 1] >= 230 && rgb[off + 2] >= 230;
                };
                const int cx = width / 2;
                const int x_min = width * 35 / 100;
                const int x_max = width * 65 / 100;
                const int max_gap = std::max(18, width / 80);
                const int probe_span = std::min(40, width / 10);
                struct PillRow { int y, lx, rx; };
                std::vector<PillRow> rows;
                for (int y = height * 72 / 100; y < height * 96 / 100; ++y) {
                    int seed = -1;
                    for (int d = 0; d <= probe_span && seed < 0; ++d) {
                        if (cx - d >= x_min && is_bright(cx - d, y)) seed = cx - d;
                        else if (cx + d < x_max && is_bright(cx + d, y)) seed = cx + d;
                    }
                    if (seed < 0) continue;
                    int lx = seed, gap = 0;
                    for (int x = seed; x >= x_min; --x) {
                        if (is_bright(x, y)) { lx = x; gap = 0; }
                        else if (++gap > max_gap) break;
                    }
                    int rx = seed; gap = 0;
                    for (int x = seed; x < x_max; ++x) {
                        if (is_bright(x, y)) { rx = x; gap = 0; }
                        else if (++gap > max_gap) break;
                    }
                    const int rw = rx - lx + 1;
                    const int mid = (lx + rx) / 2;
                    if (rw >= 75 && rw <= 280 && std::abs(mid - cx) <= std::max(12, width / 40))
                        rows.push_back({y, lx, rx});
                }
                size_t best_b = 0, best_len = 0;
                for (size_t i = 0; i < rows.size();) {
                    size_t j = i + 1;
                    while (j < rows.size() && rows[j].y <= rows[j - 1].y + 2) ++j;
                    if (j - i > best_len) { best_b = i; best_len = j - i; }
                    i = j;
                }
                if (best_len >= 24) {
                    const int by0 = rows[best_b].y;
                    const int by1 = rows[best_b + best_len - 1].y + 1;
                    const int bh = by1 - by0;
                    std::vector<int> lxs, rxs;
                    lxs.reserve(best_len); rxs.reserve(best_len);
                    for (size_t i = best_b; i < best_b + best_len; ++i) {
                        lxs.push_back(rows[i].lx);
                        rxs.push_back(rows[i].rx);
                    }
                    std::sort(lxs.begin(), lxs.end());
                    std::sort(rxs.begin(), rxs.end());
                    const int bx0 = lxs[lxs.size() / 4];
                    const int bx1 = rxs[rxs.size() * 3 / 4] + 1;
                    const int bw = bx1 - bx0;
                    const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
                    const int dpi = (bw >= 150 && bh >= 50) ? 2 : 1;
                    if (aspect >= 2.3 && aspect <= 3.6 &&
                        bw >= 88 * dpi && bw <= 124 * dpi &&
                        bh >= 26 * dpi && bh <= 44 * dpi) {
                        const int pcx = (bx0 + bx1) / 2;
                        const int pcy = (by0 + by1) / 2;
                        const int pw = 80 * dpi;
                        const int ph = 20 * dpi;
                        const unsigned char* tmpl = (dpi == 2) ? sample_get_started_2x : sample_get_started_1x;
                        double best_pill_err = std::numeric_limits<double>::max();
                        for (int dy = -3 * dpi; dy <= 3 * dpi; ++dy) {
                            for (int dx = -3 * dpi; dx <= 3 * dpi; ++dx) {
                                const int x0 = pcx + dx - pw / 2;
                                const int y0 = pcy + dy - ph / 2;
                                if (x0 < 0 || y0 < 0 || x0 + pw > width || y0 + ph > height) continue;
                                double err_sum = 0.0;
                                size_t n = 0;
                                for (int gy = 0; gy < 5; ++gy) {
                                    const int py0 = y0 + gy * ph / 5;
                                    const int py1 = std::max(py0 + 1, y0 + (gy + 1) * ph / 5);
                                    for (int gx = 0; gx < 20; ++gx) {
                                        const int px0 = x0 + gx * pw / 20;
                                        const int px1 = std::max(px0 + 1, x0 + (gx + 1) * pw / 20);
                                        for (int c = 0; c < 3; ++c) {
                                            const int delta = rect_avg(px0, py0, px1, py1, c) - tmpl[n++];
                                            err_sum += delta < 0 ? -delta : delta;
                                        }
                                    }
                                }
                                const double e = err_sum / static_cast<double>(n);
                                if (e < best_pill_err) best_pill_err = e;
                            }
                        }
                        if (best_pill_err <= 2.5) {
                            const int qx = std::clamp(static_cast<int>(static_cast<double>(pcx) * 32767.0 / width + 0.5), 0, 32767);
                            const int qy = std::clamp(static_cast<int>(static_cast<double>(pcy) * 32767.0 / height + 0.5), 0, 32767);
                            best_action = {SetupAssistantStep::Welcome, qx, qy};
                            best_error = 0.0;
                        }
                    }
                }
            }
        }
    }

    // Tight threshold intentionally rejects unfamiliar OS versions, languages and screens.
    if (best_action.step == SetupAssistantStep::Unknown || best_error > kMaxError) return {};
    return best_action;
}
}
