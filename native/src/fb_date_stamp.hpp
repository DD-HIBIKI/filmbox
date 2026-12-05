#pragma once
// FilmBox Native — Authentic 1990s Analog Quartz Date Stamp ('YY MM DD).
// Burns classic slightly slanted 7-segment LED orange-red numerals with warm film
// emulsion halation bloom into the bottom-right corner of RGB888 still images.
// Scales cleanly across 8MP (3280x2464), 1080P, 2MP, and VGA in <3 ms.

#include "fb_geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace fb {

// Format local date in classic 35mm Quartz Date style: "'26 12 04"
inline std::string format_quartz_date_now() {
    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
#if defined(_WIN32)
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    unsigned yy = static_cast<unsigned>(std::max(0, tm_now.tm_year + 1900)) % 100u;
    unsigned mm = static_cast<unsigned>(std::clamp(tm_now.tm_mon + 1, 1, 12));
    unsigned dd = static_cast<unsigned>(std::clamp(tm_now.tm_mday, 1, 31));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "'%02u %02u %02u", yy, mm, dd);
    return buf;
}

namespace quartz_detail {

// 7-segment bitmask: bit 0=A(top), 1=B(top-right), 2=C(bot-right),
// 3=D(bottom), 4=E(bot-left), 5=F(top-left), 6=G(middle).
inline uint8_t seven_seg_mask(char ch) noexcept {
    switch (ch) {
        case '0': return 0b0111111;
        case '1': return 0b0000110;
        case '2': return 0b1011011;
        case '3': return 0b1001111;
        case '4': return 0b1100110;
        case '5': return 0b1101101;
        case '6': return 0b1111101;
        case '7': return 0b0000111;
        case '8': return 0b1111111;
        case '9': return 0b1101111;
        case '-': return 0b1000000;
        default: return 0;
    }
}

// Signed distance to a rounded capsule segment from (x0,y0) to (x1,y1)
inline float dist_segment(float px, float py, float x0, float y0, float x1, float y1) noexcept {
    float vx = x1 - x0;
    float vy = y1 - y0;
    float wx = px - x0;
    float wy = py - y0;
    float len2 = vx * vx + vy * vy;
    float t = (len2 > 1e-6f) ? std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
    float dx = wx - t * vx;
    float dy = wy - t * vy;
    return std::sqrt(dx * dx + dy * dy);
}

inline void raster_capsule(std::vector<float> &mask,
                           int mw,
                           int mh,
                           float x0,
                           float y0,
                           float x1,
                           float y1,
                           float radius) {
    float pad = radius + 2.0f;
    int ix0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - pad)));
    int ix1 = std::min(mw - 1, static_cast<int>(std::ceil(std::max(x0, x1) + pad)));
    int iy0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - pad)));
    int iy1 = std::min(mh - 1, static_cast<int>(std::ceil(std::max(y0, y1) + pad)));

    for (int y = iy0; y <= iy1; ++y) {
        float *row = mask.data() + static_cast<size_t>(y) * static_cast<size_t>(mw);
        for (int x = ix0; x <= ix1; ++x) {
            float d = dist_segment(static_cast<float>(x) + 0.5f,
                                   static_cast<float>(y) + 0.5f,
                                   x0, y0, x1, y1);
            // Soft anti-aliased LED core profile
            float v = std::clamp(1.0f - (d - radius * 0.65f) / std::max(1.0f, radius * 0.55f), 0.0f, 1.0f);
            if (v > row[x]) row[x] = v;
        }
    }
}

// Fast separable box blur (3 passes approximates Gaussian film-emulsion halation glow)
inline void box_blur_separable(std::vector<float> &buf,
                               std::vector<float> &tmp,
                               int w,
                               int h,
                               int radius) {
    if (radius <= 0 || w <= 0 || h <= 0) return;
    const float inv = 1.0f / static_cast<float>(2 * radius + 1);

    // Horizontal pass
    for (int y = 0; y < h; ++y) {
        const float *src = buf.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        float *dst = tmp.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        float acc = 0.0f;
        for (int k = -radius; k <= radius; ++k) {
            acc += src[std::clamp(k, 0, w - 1)];
        }
        for (int x = 0; x < w; ++x) {
            dst[x] = acc * inv;
            int out_x = std::clamp(x - radius, 0, w - 1);
            int in_x = std::clamp(x + radius + 1, 0, w - 1);
            acc += src[in_x] - src[out_x];
        }
    }

    // Vertical pass
    for (int x = 0; x < w; ++x) {
        float acc = 0.0f;
        for (int k = -radius; k <= radius; ++k) {
            acc += tmp[static_cast<size_t>(std::clamp(k, 0, h - 1)) * static_cast<size_t>(w) +
                       static_cast<size_t>(x)];
        }
        for (int y = 0; y < h; ++y) {
            buf[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = acc * inv;
            int out_y = std::clamp(y - radius, 0, h - 1);
            int in_y = std::clamp(y + radius + 1, 0, h - 1);
            acc += tmp[static_cast<size_t>(in_y) * static_cast<size_t>(w) + static_cast<size_t>(x)] -
                   tmp[static_cast<size_t>(out_y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
        }
    }
}

}  // namespace quartz_detail

// Burn a glowing orange-red analog Quartz Date Stamp into the bottom-right corner of `img`.
// Returns true if stamped. Safe for any resolution >= 160x120.
inline bool apply_quartz_date_stamp(RgbImage &img, std::string_view date_str = {}) {
    if (img.empty() || img.w < 160u || img.h < 120u) return false;
    std::string text = date_str.empty() ? format_quartz_date_now() : std::string(date_str);
    if (text.empty()) return false;

    // Scale harmoniously with image height (~3.1% of height -> ~76 px tall at 8MP, ~16 px at VGA)
    const float H = std::max(14.0f, std::round(static_cast<float>(img.h) * 0.0315f));
    const float W = H * 0.56f;
    const float stroke_r = std::max(1.1f, H * 0.068f);
    const float gap = stroke_r * 1.15f;
    const float slant = H * 0.075f;  // Classic slight italic quartz tilt
    const float adv_digit = W + H * 0.24f;
    const float adv_space = H * 0.34f;
    const float adv_apos = H * 0.28f;

    float total_w = 0.0f;
    for (char ch : text) {
        if (ch == ' ') total_w += adv_space;
        else if (ch == '\'') total_w += adv_apos;
        else total_w += adv_digit;
    }
    if (total_w <= 1.0f) return false;

    const int glow_r = std::max(2, static_cast<int>(std::lround(H * 0.14f)));
    const int pad = glow_r * 3 + 4;
    const int mw = static_cast<int>(std::ceil(total_w + slant)) + pad * 2;
    const int mh = static_cast<int>(std::ceil(H)) + pad * 2;

    const int margin_x = std::max(8, static_cast<int>(std::lround(static_cast<float>(img.w) * 0.040f)));
    const int margin_y = std::max(8, static_cast<int>(std::lround(static_cast<float>(img.h) * 0.044f)));
    const int dst_x0 = static_cast<int>(img.w) - margin_x - (mw - pad);
    const int dst_y0 = static_cast<int>(img.h) - margin_y - (mh - pad);
    if (dst_x0 + mw <= 0 || dst_y0 + mh <= 0) return false;

    // 1. Rasterize crisp 7-segment LED core mask in local ROI
    std::vector<float> core(static_cast<size_t>(mw) * static_cast<size_t>(mh), 0.0f);
    float cx = static_cast<float>(pad);
    const float cy = static_cast<float>(pad);

    auto pt = [&](float lx, float ly, float &ox, float &oy) {
        // Italic shear: top leans right by `slant`, bottom stays anchored
        ox = cx + lx + slant * (1.0f - ly / H);
        oy = cy + ly;
    };

    for (char ch : text) {
        if (ch == ' ') {
            cx += adv_space;
            continue;
        }
        if (ch == '\'') {
            float x0, y0, x1, y1;
            pt(adv_apos * 0.55f, H * 0.02f, x0, y0);
            pt(adv_apos * 0.35f, H * 0.27f, x1, y1);
            quartz_detail::raster_capsule(core, mw, mh, x0, y0, x1, y1, stroke_r * 0.92f);
            cx += adv_apos;
            continue;
        }
        uint8_t m = quartz_detail::seven_seg_mask(ch);
        if (m != 0) {
            const float half = H * 0.5f;
            auto draw_seg = [&](float ax, float ay, float bx, float by) {
                float x0, y0, x1, y1;
                pt(ax, ay, x0, y0);
                pt(bx, by, x1, y1);
                quartz_detail::raster_capsule(core, mw, mh, x0, y0, x1, y1, stroke_r);
            };
            if (m & (1u << 0)) draw_seg(gap, 0.0f, W - gap, 0.0f);                    // A top
            if (m & (1u << 1)) draw_seg(W, gap, W, half - gap);                        // B top-right
            if (m & (1u << 2)) draw_seg(W, half + gap, W, H - gap);                    // C bot-right
            if (m & (1u << 3)) draw_seg(gap, H, W - gap, H);                           // D bottom
            if (m & (1u << 4)) draw_seg(0.0f, half + gap, 0.0f, H - gap);              // E bot-left
            if (m & (1u << 5)) draw_seg(0.0f, gap, 0.0f, half - gap);                  // F top-left
            if (m & (1u << 6)) draw_seg(gap, half, W - gap, half);                     // G middle
        }
        cx += adv_digit;
    }

    // 2. Build warm emulsion halation halo (inner tight glow + outer wide red-orange bloom)
    std::vector<float> halo = core;
    std::vector<float> tmp(core.size(), 0.0f);
    const int r1 = std::max(1, glow_r / 2);
    quartz_detail::box_blur_separable(halo, tmp, mw, mh, r1);
    quartz_detail::box_blur_separable(halo, tmp, mw, mh, glow_r);
    quartz_detail::box_blur_separable(halo, tmp, mw, mh, glow_r);

    // 3. Composite onto RGB888 still: warm crimson halation + luminous quartz orange-red core
    //    Uses gentle contrast-aware saturation on bright areas so date stays legible on bright skies!
    for (int ly = 0; ly < mh; ++ly) {
        int iy = dst_y0 + ly;
        if (iy < 0 || iy >= static_cast<int>(img.h)) continue;
        uint8_t *row = img.pixels.data() + static_cast<size_t>(iy) * static_cast<size_t>(img.w) * 3u;
        const size_t loff = static_cast<size_t>(ly) * static_cast<size_t>(mw);

        for (int lx = 0; lx < mw; ++lx) {
            int ix = dst_x0 + lx;
            if (ix < 0 || ix >= static_cast<int>(img.w)) continue;
            const float c = core[loff + static_cast<size_t>(lx)];
            const float h = halo[loff + static_cast<size_t>(lx)];
            if (c <= 1e-4f && h <= 1e-4f) continue;

            uint8_t *px = row + static_cast<size_t>(ix) * 3u;
            float r = static_cast<float>(px[0]);
            float g = static_cast<float>(px[1]);
            float b = static_cast<float>(px[2]);

            // Subtle warm emulsion darkening only when background is very bright (keeps orange glow crisp on snow/sky)
            const float bg_luma = (0.299f * r + 0.587f * g + 0.114f * b) / 255.0f;
            if (bg_luma > 0.55f) {
                const float bright_t = (bg_luma - 0.55f) / 0.45f;
                const float dim = 1.0f - 0.36f * bright_t * std::min(1.0f, h * 2.2f + c);
                r *= dim;
                g *= dim;
                b *= dim;
            }

            // Outer deep crimson-orange halation (emulsion bleed)
            const float ha = std::min(1.0f, h * 1.65f);
            r = std::min(255.0f, r + ha * 175.0f);
            g = std::min(255.0f, g + ha * 42.0f);
            b = std::max(0.0f, b * (1.0f - 0.35f * ha) + ha * 6.0f);

            // Inner glowing quartz orange-amber LED filament core
            if (c > 1e-4f) {
                const float ca = std::min(1.0f, c * 1.10f);
                const float hot = c * c;  // Warm amber-yellow center highlight
                const float led_r = 255.0f;
                const float led_g = 112.0f + 78.0f * hot;
                const float led_b = 18.0f + 42.0f * hot;
                r = r * (1.0f - ca) + led_r * ca;
                g = g * (1.0f - ca) + led_g * ca;
                b = b * (1.0f - ca) + led_b * ca;
            }

            px[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(r + 0.5f), 0, 255));
            px[1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g + 0.5f), 0, 255));
            px[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(b + 0.5f), 0, 255));
        }
    }
    return true;
}

}  // namespace fb
