#pragma once
// FilmBox Native — Authentic 1990s Analog Quartz Data Back Date Stamp ('YY MM DD).
// Imprints crisp slightly slanted 7-segment orange-red / crimson numerals with ROI
// brightness-and-warmth adaptation and a tiny crisp dark micro-shadow (ZERO bloom/glow halo).
// Scales cleanly across 8MP (3280x2464), 1080P, 2MP, and VGA in <2 ms.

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
            // Crisp anti-aliased Data Back ink/imprint edge (~1.2px AA feather, no mushy blur)
            float v = std::clamp(1.0f - (d - radius * 0.82f) / std::max(1.0f, radius * 0.28f), 0.0f, 1.0f);
            if (v > row[x]) row[x] = v;
        }
    }
}

}  // namespace quartz_detail

struct DateStampRect {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    int mask_x0 = 0;
    int mask_y0 = 0;
    int mask_w = 0;
    int mask_h = 0;
    float bg_luma = 0.0f;
    std::vector<uint8_t> core_mask;  // crisp 0..255 7-segment stroke mask for optional HDR LED glow
    bool valid() const noexcept { return x1 > x0 && y1 > y0; }
};

// Imprint crisp ROI-adaptive Quartz Data Back numerals into the bottom-right corner of `img`
// (no bloom/glow pass; optionally returns the stamped bounding box for HDR Gain Map suppression).
inline bool apply_quartz_date_stamp(RgbImage &img,
                                    std::string_view date_str = {},
                                    DateStampRect *out_rect = nullptr) {
    if (out_rect) *out_rect = {};
    if (img.empty() || img.w < 160u || img.h < 120u) return false;
    std::string text = date_str.empty() ? format_quartz_date_now() : std::string(date_str);
    if (text.empty()) return false;

    // Scale harmoniously with image height (~3.15% of height -> ~78 px tall at 8MP, ~16 px at VGA)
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

    const int sh_off = std::max(1, static_cast<int>(std::lround(H * 0.025f)));  // crisp 1..2 px micro-shadow
    const int pad = std::max(6, static_cast<int>(std::ceil(stroke_r)) + sh_off + 3);
    const int mw = static_cast<int>(std::ceil(total_w + slant)) + pad * 2;
    const int mh = static_cast<int>(std::ceil(H)) + pad * 2;

    const int margin_x = std::max(8, static_cast<int>(std::lround(static_cast<float>(img.w) * 0.040f)));
    const int margin_y = std::max(8, static_cast<int>(std::lround(static_cast<float>(img.h) * 0.044f)));
    const int dst_x0 = static_cast<int>(img.w) - margin_x - (mw - pad);
    const int dst_y0 = static_cast<int>(img.h) - margin_y - (mh - pad);
    if (dst_x0 + mw <= 0 || dst_y0 + mh <= 0) return false;

    // 1. Rasterize crisp anti-aliased 7-segment core mask in local ROI (ZERO bloom blur!)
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

    // 2. Measure ROI average brightness & warmth (R-B) for cohesive adaptive Data Back ink color
    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
    uint64_t roi_px = 0;
    for (int ly = 0; ly < mh; ++ly) {
        const int iy = dst_y0 + ly;
        if (iy < 0 || iy >= static_cast<int>(img.h)) continue;
        const uint8_t *row = img.pixels.data() + static_cast<size_t>(iy) * static_cast<size_t>(img.w) * 3u;
        for (int lx = 0; lx < mw; ++lx) {
            const int ix = dst_x0 + lx;
            if (ix < 0 || ix >= static_cast<int>(img.w)) continue;
            const uint8_t *px = row + static_cast<size_t>(ix) * 3u;
            sum_r += px[0];
            sum_g += px[1];
            sum_b += px[2];
            ++roi_px;
        }
    }
    const float inv_roi = (roi_px > 0) ? static_cast<float>(1.0 / (static_cast<double>(roi_px) * 255.0)) : 0.0f;
    const float mean_r = static_cast<float>(sum_r) * inv_roi;
    const float mean_g = static_cast<float>(sum_g) * inv_roi;
    const float mean_b = static_cast<float>(sum_b) * inv_roi;
    const float mean_luma = 0.299f * mean_r + 0.587f * mean_g + 0.114f * mean_b;
    const float mean_warm = mean_r - mean_b;

    const float bright_t = std::clamp((mean_luma - 0.35f) / 0.42f, 0.0f, 1.0f);
    const float warm_t = std::clamp((mean_warm - 0.12f) / 0.28f, 0.0f, 1.0f);
    const float roi_adapt = std::clamp(std::max(bright_t, warm_t * 0.85f), 0.0f, 1.0f);

    // Cohesive Data Back imprint color across all digits:
    //   Dark/neutral bg (roi_adapt=0) -> crisp retro orange-red (248, 86, 20)
    //   Light / warm-wood / white bg (roi_adapt=1) -> deep crimson-vermilion (196, 26, 14)
    const float ink_r = 248.0f + (196.0f - 248.0f) * roi_adapt;
    const float ink_g =  86.0f + ( 26.0f -  86.0f) * roi_adapt;
    const float ink_b =  20.0f + ( 14.0f -  20.0f) * roi_adapt;
    const float ink_opacity = 0.91f + 0.05f * roi_adapt;

    // 3. Composite crisp Data Back imprint + tiny 1..2 px dark micro-shadow on bright backgrounds (ZERO bloom!)
    auto core_at = [&](int x, int y) noexcept -> float {
        if (x < 0 || x >= mw || y < 0 || y >= mh) return 0.0f;
        return core[static_cast<size_t>(y) * static_cast<size_t>(mw) + static_cast<size_t>(x)];
    };

    for (int ly = 0; ly < mh; ++ly) {
        const int iy = dst_y0 + ly;
        if (iy < 0 || iy >= static_cast<int>(img.h)) continue;
        uint8_t *row = img.pixels.data() + static_cast<size_t>(iy) * static_cast<size_t>(img.w) * 3u;

        for (int lx = 0; lx < mw; ++lx) {
            const int ix = dst_x0 + lx;
            if (ix < 0 || ix >= static_cast<int>(img.w)) continue;
            const float c = core_at(lx, ly);
            const float dil = std::max({
                c,
                core_at(lx - 1, ly), core_at(lx + 1, ly),
                core_at(lx, ly - 1), core_at(lx, ly + 1),
                core_at(lx - sh_off, ly - sh_off)
            });
            const float edge_sh = std::max(0.0f, dil - c);
            if (c <= 1e-4f && edge_sh <= 1e-4f) continue;

            uint8_t *px = row + static_cast<size_t>(ix) * 3u;
            float r = static_cast<float>(px[0]);
            float g = static_cast<float>(px[1]);
            float b = static_cast<float>(px[2]);

            if (edge_sh > 1e-4f) {
                const float pix_luma = (0.299f * r + 0.587f * g + 0.114f * b) * (1.0f / 255.0f);
                const float pix_adapt = std::clamp(std::max(roi_adapt, (pix_luma - 0.40f) / 0.45f), 0.0f, 1.0f);
                const float sa = edge_sh * (0.12f + 0.34f * pix_adapt);
                r = r * (1.0f - sa) + 18.0f * sa;
                g = g * (1.0f - sa) + 10.0f * sa;
                b = b * (1.0f - sa) +  8.0f * sa;
            }

            if (c > 1e-4f) {
                const float ca = std::clamp(c * ink_opacity, 0.0f, 1.0f);
                r = r * (1.0f - ca) + ink_r * ca;
                g = g * (1.0f - ca) + ink_g * ca;
                b = b * (1.0f - ca) + ink_b * ca;
            }

            px[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(r + 0.5f), 0, 255));
            px[1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g + 0.5f), 0, 255));
            px[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(b + 0.5f), 0, 255));
        }
    }

    if (out_rect) {
        out_rect->x0 = std::max(0, dst_x0);
        out_rect->y0 = std::max(0, dst_y0);
        out_rect->x1 = std::min(static_cast<int>(img.w), dst_x0 + mw);
        out_rect->y1 = std::min(static_cast<int>(img.h), dst_y0 + mh);
        out_rect->mask_x0 = dst_x0;
        out_rect->mask_y0 = dst_y0;
        out_rect->mask_w = mw;
        out_rect->mask_h = mh;
        out_rect->bg_luma = mean_luma;
        out_rect->core_mask.resize(core.size());
        for (size_t i = 0; i < core.size(); ++i) {
            out_rect->core_mask[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(core[i] * 255.0f + 0.5f), 0, 255));
        }
    }
    return true;
}

}  // namespace fb
