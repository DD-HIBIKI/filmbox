#pragma once
// FilmBox Native — ISO 21496-1 + CIPA MPF + Ultra HDR (hdrgm) Gain Map Engine.
// Pure portable C++20 (zero external dependencies) — generates native HDR JPEGs
// recognized by Apple iOS 18+ iPhone Photos, macOS Preview, Android Google Photos,
// and Chrome, while remaining 100% backward-compatible with standard SDR viewers.

#include "fb_geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fb {

struct GainMapResult {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> gray;  // w * h single-channel 8-bit gain map (empty => save clean SDR)
    float max_stops = 0.0f;     // log2 headroom (e.g. 0.5 .. 2.0 stops; 0 => SDR)
    float mean_gain = 0.0f;     // average pixel value (0..255) for telemetry
    bool used_bracket = false;  // true if computed from real -2 EV physical sensor bracket
    int shift_x = 0;            // aligned dark_small horizontal shift at 1/4 scale (px)
    int shift_y = 0;            // aligned dark_small vertical shift at 1/4 scale (px)
    float eff_exp_ratio = 0.0f; // calibrated 0EV/-2EV linear exposure ratio
};

namespace hdr_detail {

inline constexpr float kHdrOffset = 0.015625f;  // 1/64 per ISO 21496-1 / Ultra HDR best practice

inline const std::array<float, 256> &srgb_to_linear_lut() noexcept {
    static const std::array<float, 256> tbl = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            double c = static_cast<double>(i) / 255.0;
            double lin = (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
            t[static_cast<size_t>(i)] = static_cast<float>(lin);
        }
        return t;
    }();
    return tbl;
}

// Inverse of IMX219 VC4 ISP `rpi.contrast` 33-point gamma_curve (docs/tuning/imx219-vc4.json).
// Empirically verified on live Cardputer Zero raw 0EV/-2EV pairs (lux 25..2266):
// invISP(raw0) / invISP(dark) stays flat at 4.00 +/- 0.05 across u8=40..252 (vs 8.3x -> 2.8x error with sRGB!).
inline const std::array<float, 256> &isp_to_linear_lut() noexcept {
    static const std::array<float, 256> tbl = [] {
        static constexpr std::array<double, 33> kIn{
            0, 1024, 2048, 3072, 4096, 5120, 6144, 7168, 8192, 9216, 10240, 11264, 12288,
            13312, 14336, 15360, 16384, 18432, 20480, 22528, 24576, 26624, 28672, 30720,
            32768, 36864, 40960, 45056, 49152, 53248, 57344, 61440, 65535
        };
        static constexpr std::array<double, 33> kOut{
            0, 5040, 9338, 12356, 15312, 18051, 20790, 23193, 25744, 27942, 30035, 32005, 33975,
            35815, 37600, 39168, 40642, 43379, 45749, 47753, 49621, 51253, 52698, 53796,
            54876, 57012, 58656, 59954, 61183, 62355, 63419, 64476, 65535
        };
        std::array<float, 256> t{};
        size_t seg = 0;
        for (int i = 0; i < 256; ++i) {
            const double y = static_cast<double>(i) * (65535.0 / 255.0);
            while (seg + 1u < kOut.size() - 1u && kOut[seg + 1u] < y) ++seg;
            const double dy = std::max(1e-6, kOut[seg + 1u] - kOut[seg]);
            const double frac = std::clamp((y - kOut[seg]) / dy, 0.0, 1.0);
            const double x = kIn[seg] + frac * (kIn[seg + 1u] - kIn[seg]);
            t[static_cast<size_t>(i)] = static_cast<float>(x / 65535.0);
        }
        return t;
    }();
    return tbl;
}

inline float smoothstep(float edge0, float edge1, float x) noexcept {
    float t = std::clamp((x - edge0) / std::max(1e-6f, edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Cache-friendly row-major O(N) float box filter (horizontal + row-major vertical sliding sum).
inline void box_filter_f32(const std::vector<float> &src,
                           std::vector<float> &tmp,
                           std::vector<float> &dst,
                           uint32_t w,
                           uint32_t h,
                           int radius) {
    const size_t total = static_cast<size_t>(w) * h;
    if (radius <= 0 || w < 2u || h < 2u) {
        dst = src;
        return;
    }
    tmp.resize(total);
    dst.resize(total);
    const int wi = static_cast<int>(w);
    const int hi = static_cast<int>(h);
    const float inv_k = 1.0f / static_cast<float>(2 * radius + 1);

    // Horizontal pass (sequential per row)
    for (int y = 0; y < hi; ++y) {
        const float *srow = src.data() + static_cast<size_t>(y) * w;
        float *drow = tmp.data() + static_cast<size_t>(y) * w;
        float acc = srow[0] * static_cast<float>(radius + 1);
        for (int dx = 1; dx <= radius; ++dx) acc += srow[std::min(dx, wi - 1)];
        for (int x = 0; x < wi; ++x) {
            drow[x] = acc * inv_k;
            acc += srow[std::min(x + radius + 1, wi - 1)] - srow[std::max(x - radius, 0)];
        }
    }

    // Vertical pass (100% row-major with L1-resident column accumulator -> zero cache thrash!)
    std::vector<float> col_acc(w, 0.0f);
    const float *r0 = tmp.data();
    const float init_w = static_cast<float>(radius + 1);
    for (int x = 0; x < wi; ++x) col_acc[static_cast<size_t>(x)] = r0[x] * init_w;
    for (int dy = 1; dy <= radius; ++dy) {
        const float *ry = tmp.data() + static_cast<size_t>(std::min(dy, hi - 1)) * w;
        for (int x = 0; x < wi; ++x) col_acc[static_cast<size_t>(x)] += ry[x];
    }
    for (int y = 0; y < hi; ++y) {
        float *drow = dst.data() + static_cast<size_t>(y) * w;
        const float *r_add = tmp.data() + static_cast<size_t>(std::min(y + radius + 1, hi - 1)) * w;
        const float *r_sub = tmp.data() + static_cast<size_t>(std::max(y - radius, 0)) * w;
        for (int x = 0; x < wi; ++x) {
            const float cur = col_acc[static_cast<size_t>(x)];
            drow[x] = cur * inv_k;
            col_acc[static_cast<size_t>(x)] = cur + r_add[x] - r_sub[x];
        }
    }
}

inline std::vector<float> downsample_gray_f32(const std::vector<float> &src,
                                              uint32_t w, uint32_t h,
                                              uint32_t factor,
                                              uint32_t &ow, uint32_t &oh) {
    ow = w / factor;
    oh = h / factor;
    std::vector<float> out(static_cast<size_t>(ow) * oh, 0.0f);
    if (ow == 0u || oh == 0u) return out;
    if (factor == 2u) {
        for (uint32_t y = 0; y < oh; ++y) {
            const float *r0 = src.data() + static_cast<size_t>(y * 2u) * w;
            const float *r1 = r0 + w;
            float *d = out.data() + static_cast<size_t>(y) * ow;
            for (uint32_t x = 0; x < ow; ++x) {
                const uint32_t sx = x * 2u;
                d[x] = 0.25f * (r0[sx] + r0[sx + 1u] + r1[sx] + r1[sx + 1u]);
            }
        }
        return out;
    }
    const float inv = 1.0f / static_cast<float>(factor * factor);
    for (uint32_t y = 0; y < oh; ++y) {
        for (uint32_t x = 0; x < ow; ++x) {
            float s = 0.0f;
            for (uint32_t dy = 0; dy < factor; ++dy) {
                const float *row = src.data() + static_cast<size_t>(y * factor + dy) * w + static_cast<size_t>(x) * factor;
                for (uint32_t dx = 0; dx < factor; ++dx) s += row[dx];
            }
            out[static_cast<size_t>(y) * ow + x] = s * inv;
        }
    }
    return out;
}

// Edge-preserving O(N) Fast Guided Filter (He & Sun 2015):
// Only large-radius filters on large images subsample the coefficients.
inline std::vector<float> guided_filter_gray(const std::vector<float> &guide_I,
                                             const std::vector<float> &src_p,
                                             uint32_t w,
                                             uint32_t h,
                                             int radius,
                                             float eps) {
    const size_t total = static_cast<size_t>(w) * h;
    if (radius <= 0 || w < 3u || h < 3u || guide_I.size() != total || src_p.size() != total) {
        return src_p;
    }

    const bool use_sub = (w >= 400u && h >= 300u && radius >= 6);
    uint32_t sw = w, sh = h;
    std::vector<float> I_sub, p_sub;
    const std::vector<float> *I_ptr = &guide_I;
    const std::vector<float> *p_ptr = &src_p;
    int r_eff = radius;
    if (use_sub) {
        I_sub = downsample_gray_f32(guide_I, w, h, 2u, sw, sh);
        p_sub = downsample_gray_f32(src_p, w, h, 2u, sw, sh);
        I_ptr = &I_sub;
        p_ptr = &p_sub;
        r_eff = std::max(1, radius / 2);
    }

    const size_t stotal = static_cast<size_t>(sw) * sh;
    std::vector<float> tmp(stotal), mean_I(stotal), mean_p(stotal), prod(stotal), mean_Ip(stotal), mean_II(stotal);
    box_filter_f32(*I_ptr, tmp, mean_I, sw, sh, r_eff);
    box_filter_f32(*p_ptr, tmp, mean_p, sw, sh, r_eff);

    for (size_t i = 0; i < stotal; ++i) prod[i] = (*I_ptr)[i] * (*p_ptr)[i];
    box_filter_f32(prod, tmp, mean_Ip, sw, sh, r_eff);

    for (size_t i = 0; i < stotal; ++i) prod[i] = (*I_ptr)[i] * (*I_ptr)[i];
    box_filter_f32(prod, tmp, mean_II, sw, sh, r_eff);

    // Reuse `prod` as `a`, `mean_Ip` as `b`
    std::vector<float> &a = prod;
    std::vector<float> &b = mean_Ip;
    for (size_t i = 0; i < stotal; ++i) {
        const float cov = mean_Ip[i] - mean_I[i] * mean_p[i];
        const float var = std::max(0.0f, mean_II[i] - mean_I[i] * mean_I[i]);
        const float ai = cov / (var + eps);
        a[i] = ai;
        b[i] = mean_p[i] - ai * mean_I[i];
    }

    // Reuse the input means and write the full-scale result in place. At
    // 820x616 this avoids three additional float maps (~5.8 MiB).
    auto mean_a = std::move(mean_I);
    auto mean_b = std::move(mean_p);
    box_filter_f32(a, tmp, mean_a, sw, sh, r_eff);
    box_filter_f32(b, tmp, mean_b, sw, sh, r_eff);

    if (!use_sub) {
        for (size_t i = 0; i < total; ++i) {
            mean_a[i] = mean_a[i] * guide_I[i] + mean_b[i];
        }
        return mean_a;
    }

    std::vector<float> out(total);
    // Precompute horizontal bilinear upsample coordinates once (~10 KB in L1)
    std::vector<uint32_t> ux0(w), ux1(w);
    std::vector<float> uwx(w);
    const float sx = static_cast<float>(sw) / static_cast<float>(w);
    const float sy = static_cast<float>(sh) / static_cast<float>(h);
    for (uint32_t x = 0; x < w; ++x) {
        const float fx = std::clamp((static_cast<float>(x) + 0.5f) * sx - 0.5f, 0.0f, static_cast<float>(sw - 1u));
        const uint32_t x0 = static_cast<uint32_t>(fx);
        ux0[x] = x0;
        ux1[x] = std::min(x0 + 1u, sw - 1u);
        uwx[x] = fx - static_cast<float>(x0);
    }
    for (uint32_t y = 0; y < h; ++y) {
        const float fy = std::clamp((static_cast<float>(y) + 0.5f) * sy - 0.5f, 0.0f, static_cast<float>(sh - 1u));
        const uint32_t y0 = static_cast<uint32_t>(fy);
        const uint32_t y1 = std::min(y0 + 1u, sh - 1u);
        const float wy = fy - static_cast<float>(y0);
        const float iwy = 1.0f - wy;
        const float *a0 = mean_a.data() + static_cast<size_t>(y0) * sw;
        const float *a1 = mean_a.data() + static_cast<size_t>(y1) * sw;
        const float *b0 = mean_b.data() + static_cast<size_t>(y0) * sw;
        const float *b1 = mean_b.data() + static_cast<size_t>(y1) * sw;
        const float *gi = guide_I.data() + static_cast<size_t>(y) * w;
        float *dst = out.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t x0 = ux0[x];
            const uint32_t x1 = ux1[x];
            const float wx = uwx[x];
            const float iwx = 1.0f - wx;
            const float ma = (a0[x0] * iwx + a0[x1] * wx) * iwy + (a1[x0] * iwx + a1[x1] * wx) * wy;
            const float mb = (b0[x0] * iwx + b0[x1] * wx) * iwy + (b1[x0] * iwx + b1[x1] * wx) * wy;
            dst[x] = ma * gi[x] + mb;
        }
    }
    return out;
}

// Fast L1 grayscale gradient magnitude `(w-1) x (h-1)` for shift alignment (zero sqrt latency).
inline void grad_mag_2d(const std::vector<float> &gray, uint32_t w, uint32_t h,
                        std::vector<float> &grad) {
    if (w < 2u || h < 2u) {
        grad.clear();
        return;
    }
    const uint32_t gw = w - 1u;
    const uint32_t gh = h - 1u;
    grad.resize(static_cast<size_t>(gw) * gh);
    for (uint32_t y = 0; y < gh; ++y) {
        const float *r0 = gray.data() + static_cast<size_t>(y) * w;
        const float *r1 = r0 + w;
        float *dst = grad.data() + static_cast<size_t>(y) * gw;
        for (uint32_t x = 0; x < gw; ++x) {
            dst[x] = std::abs(r0[x + 1u] - r0[x]) + std::abs(r1[x] - r0[x]);
        }
    }
}

inline bool search_shift_ncc(const std::vector<float> &ga,
                             const std::vector<float> &gb,
                             uint32_t gw, uint32_t gh,
                             int cx, int cy, int rad, int step,
                             int &out_dx, int &out_dy,
                             double &out_best_corr, double &out_zero_corr) {
    const int pad = std::max(std::abs(cx) + rad + 2, std::abs(cy) + rad + 2);
    const int x0 = pad;
    const int y0 = pad;
    const int x1 = static_cast<int>(gw) - pad;
    const int y1 = static_cast<int>(gh) - pad;
    const int st = std::max(1, step);
    if (x1 - x0 < 8 || y1 - y0 < 8) {
        out_dx = cx;
        out_dy = cy;
        out_best_corr = 0.0;
        out_zero_corr = 0.0;
        return false;
    }

    size_t count = 0;
    double sum_a = 0.0, sum_aa = 0.0;
    for (int y = y0; y < y1; y += st) {
        const float *ra = ga.data() + static_cast<size_t>(y) * gw;
        float r_a = 0.0f, r_aa = 0.0f;
        for (int x = x0; x < x1; x += st) {
            const float a = ra[x];
            r_a += a;
            r_aa += a * a;
            ++count;
        }
        sum_a += static_cast<double>(r_a);
        sum_aa += static_cast<double>(r_aa);
    }
    if (count < 16u) {
        out_dx = 0;
        out_dy = 0;
        out_best_corr = 0.0;
        out_zero_corr = 0.0;
        return false;
    }
    const double inv_n = 1.0 / static_cast<double>(count);
    const double mean_a = sum_a * inv_n;
    const double var_a = sum_aa - sum_a * mean_a;
    if (var_a < 1e-6) {
        out_dx = 0;
        out_dy = 0;
        out_best_corr = 0.0;
        out_zero_corr = 0.0;
        return false;
    }
    const double norm_a = std::sqrt(var_a);

    // Single-pass NCC: accumulates sum_b, sum_bb, sum_ab simultaneously (2x fewer DRAM reads!)
    auto eval_ncc = [&](int dx, int dy) -> double {
        double sum_b = 0.0, sum_bb = 0.0, sum_ab = 0.0;
        for (int y = y0; y < y1; y += st) {
            const float *ra = ga.data() + static_cast<size_t>(y) * gw;
            const float *rb = gb.data() + static_cast<size_t>(y + dy) * gw + dx;
            float r_b = 0.0f, r_bb = 0.0f, r_ab = 0.0f;
            for (int x = x0; x < x1; x += st) {
                const float b = rb[x];
                r_b += b;
                r_bb += b * b;
                r_ab += ra[x] * b;
            }
            sum_b += static_cast<double>(r_b);
            sum_bb += static_cast<double>(r_bb);
            sum_ab += static_cast<double>(r_ab);
        }
        const double var_b = sum_bb - sum_b * sum_b * inv_n;
        if (var_b < 1e-6) return 0.0;
        const double cov = sum_ab - mean_a * sum_b;
        return cov / (norm_a * std::sqrt(var_b));
    };

    out_zero_corr = eval_ncc(0, 0);
    double best_c = out_zero_corr;
    int best_x = 0;
    int best_y = 0;
    for (int dy = cy - rad; dy <= cy + rad; ++dy) {
        for (int dx = cx - rad; dx <= cx + rad; ++dx) {
            if (x0 + dx < 0 || x1 + dx > static_cast<int>(gw) ||
                y0 + dy < 0 || y1 + dy > static_cast<int>(gh)) continue;
            const double c = (dx == 0 && dy == 0) ? out_zero_corr : eval_ncc(dx, dy);
            if (c > best_c) {
                best_c = c;
                best_x = dx;
                best_y = dy;
            }
        }
    }
    out_dx = best_x;
    out_dy = best_y;
    out_best_corr = best_c;
    return true;
}

// Coarse-to-fine global translation alignment between 0 EV `raw0_gray` and -2 EV `dark_gray`
// (handles ±64 px handheld motion at 8MP in <10 ms on Cortex-A53).
inline void estimate_bracket_shift(const std::vector<float> &raw0_gray,
                                   const std::vector<float> &dark_gray,
                                   uint32_t w, uint32_t h,
                                   int &out_dx, int &out_dy) {
    out_dx = 0;
    out_dy = 0;
    if (w < 32u || h < 24u) return;

    int dx = 0, dy = 0;
    double best_c = 0.0, zero_c = 0.0;
    const bool large = (w >= 256u && h >= 192u);

    if (large) {
        // Level 2: 1/4 of 1/4 = ~205x154, search ±4 (±16 at 1/4 = ±64px at 8MP)
        uint32_t cw = 0, ch = 0;
        auto r_c = downsample_gray_f32(raw0_gray, w, h, 4u, cw, ch);
        auto d_c = downsample_gray_f32(dark_gray, w, h, 4u, cw, ch);
        std::vector<float> ga, gb;
        grad_mag_2d(r_c, cw, ch, ga);
        grad_mag_2d(d_c, cw, ch, gb);
        if (cw > 1u && ch > 1u) {
            search_shift_ncc(ga, gb, cw - 1u, ch - 1u, 0, 0, 4, 1, dx, dy, best_c, zero_c);
        }

        // Level 1: 1/2 of 1/4 = ~410x308, refine ±2 (step=2) around (dx*2, dy*2)
        uint32_t mw = 0, mh = 0;
        auto r_m = downsample_gray_f32(raw0_gray, w, h, 2u, mw, mh);
        auto d_m = downsample_gray_f32(dark_gray, w, h, 2u, mw, mh);
        grad_mag_2d(r_m, mw, mh, ga);
        grad_mag_2d(d_m, mw, mh, gb);
        if (mw > 1u && mh > 1u) {
            search_shift_ncc(ga, gb, mw - 1u, mh - 1u, dx * 2, dy * 2, 2, 2, dx, dy, best_c, zero_c);
        }
        dx *= 2;
        dy *= 2;
    }

    // Level 0: full 1/4 scale (e.g. 820x616), fine refine ±1 with step=2 (or ±4 step=1 on small images)
    const int fine_rad = large ? 1 : 4;
    const int fine_step = large ? 2 : 1;
    std::vector<float> ga0, gb0;
    grad_mag_2d(raw0_gray, w, h, ga0);
    grad_mag_2d(dark_gray, w, h, gb0);
    if (w > 1u && h > 1u) {
        int fx = 0, fy = 0;
        if (search_shift_ncc(ga0, gb0, w - 1u, h - 1u, dx, dy, fine_rad, fine_step, fx, fy, best_c, zero_c)) {
            if (best_c > zero_c + 0.02 && best_c > 0.15) {
                out_dx = fx;
                out_dy = fy;
            }
        }
    }
}

inline void push_u16_be(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void push_u32_be(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void push_i32_be(std::vector<uint8_t> &out, int32_t v) {
    push_u32_be(out, static_cast<uint32_t>(v));
}

inline void append_str(std::vector<uint8_t> &out, const std::string &s) {
    out.insert(out.end(), s.begin(), s.end());
}

inline void append_marker(std::vector<uint8_t> &out, uint8_t marker_code, const std::vector<uint8_t> &payload) {
    out.push_back(0xFFu);
    out.push_back(marker_code);
    push_u16_be(out, static_cast<uint16_t>(payload.size() + 2u));
    out.insert(out.end(), payload.begin(), payload.end());
}

// Find byte offset immediately after SOI (FF D8) and optional leading APP0 JFIF (FF E0) marker.
inline size_t jpeg_metadata_insert_pos(const std::vector<uint8_t> &jpg) {
    if (jpg.size() < 4u || jpg[0] != 0xFFu || jpg[1] != 0xD8u) return 0u;
    size_t pos = 2u;
    if (pos + 4u <= jpg.size() && jpg[pos] == 0xFFu && jpg[pos + 1] == 0xE0u) {
        uint16_t seg_len = static_cast<uint16_t>((static_cast<uint16_t>(jpg[pos + 2]) << 8) | jpg[pos + 3]);
        if (seg_len >= 2u && pos + 2u + seg_len <= jpg.size()) {
            pos += 2u + seg_len;
        }
    }
    return pos;
}

inline std::vector<uint8_t> build_iso21496_primary_payload() {
    // ISO/TS 21496-1 primary image APP2 version marker:
    //   28 B URN + NUL, u16 BE min_version=0, u16 BE writer_version=0  (32 bytes payload)
    static constexpr char kUrn[] = "urn:iso:std:iso:ts:21496:-1";
    std::vector<uint8_t> p;
    p.reserve(32u);
    p.insert(p.end(), kUrn, kUrn + sizeof(kUrn));  // includes trailing NUL (28 bytes)
    push_u16_be(p, 0u);  // minimum_version
    push_u16_be(p, 0u);  // writer_version
    return p;
}

inline std::vector<uint8_t> build_iso21496_gainmap_payload(float max_stops) {
    // ISO/TS 21496-1 full gain map APP2 metadata (single-channel grayscale, use_base_colour_space=1):
    //   28 B URN + NUL
    //   u16 BE minimum_version = 0
    //   u16 BE writer_version  = 0
    //   u8     flags           = 0x40 (bit7=0 single-ch, bit6=1 use_base_colour_space, bits5..0=0)
    //   u32/u32 base_hdr_headroom      = 0 / 1   (SDR base)
    //   u32/u32 alternate_hdr_headroom = round(max_stops * 1e6) / 1000000
    //   Channel 0 (5 rationals = 40 B):
    //     i32/u32 gain_map_min     = 0 / 1
    //     i32/u32 gain_map_max     = round(max_stops * 1e6) / 1000000
    //     u32/u32 gamma            = 1 / 1
    //     i32/u32 base_offset      = 1 / 64  (0.015625)
    //     i32/u32 alternate_offset = 1 / 64  (0.015625)
    // Total payload = 89 bytes (+ 2 length bytes = 91 = 0x005B).
    static constexpr char kUrn[] = "urn:iso:std:iso:ts:21496:-1";
    const uint32_t kDen = 1000000u;
    const float clamped = std::clamp(max_stops, 0.25f, 4.0f);
    const uint32_t max_num = static_cast<uint32_t>(std::lround(static_cast<double>(clamped) * kDen));

    std::vector<uint8_t> p;
    p.reserve(89u);
    p.insert(p.end(), kUrn, kUrn + sizeof(kUrn));  // 28 bytes including NUL
    push_u16_be(p, 0u);          // minimum_version
    push_u16_be(p, 0u);          // writer_version
    p.push_back(0x40u);          // flags: single-channel, use_base_colour_space=true
    push_u32_be(p, 0u);          // base_hdr_headroom_n
    push_u32_be(p, 1u);          // base_hdr_headroom_d
    push_u32_be(p, max_num);     // alternate_hdr_headroom_n
    push_u32_be(p, kDen);        // alternate_hdr_headroom_d

    // Channel 0
    push_i32_be(p, 0);                            // gain_map_min_n
    push_u32_be(p, 1u);                           // gain_map_min_d
    push_i32_be(p, static_cast<int32_t>(max_num));// gain_map_max_n
    push_u32_be(p, kDen);                         // gain_map_max_d
    push_u32_be(p, 1u);                           // gamma_n
    push_u32_be(p, 1u);                           // gamma_d
    push_i32_be(p, 1);                            // base_offset_n (1/64 = 0.015625)
    push_u32_be(p, 64u);                          // base_offset_d
    push_i32_be(p, 1);                            // alternate_offset_n (1/64 = 0.015625)
    push_u32_be(p, 64u);                          // alternate_offset_d
    return p;
}

inline std::vector<uint8_t> build_primary_xmp_payload(size_t gainmap_jpeg_size) {
    static constexpr char kXmpHdr[] = "http://ns.adobe.com/xap/1.0/";
    std::string xml =
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"FilmBox UltraHDR\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\" "
        "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" "
        "xmlns:Container=\"http://ns.google.com/photos/1.0/container/\" "
        "xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\" "
        "hdrgm:Version=\"1.0\">"
        "<Container:Directory><rdf:Seq>"
        "<rdf:li rdf:parseType=\"Resource\">"
        "<Container:Item Item:Semantic=\"Primary\" Item:Mime=\"image/jpeg\"/>"
        "</rdf:li>"
        "<rdf:li rdf:parseType=\"Resource\">"
        "<Container:Item Item:Semantic=\"GainMap\" Item:Mime=\"image/jpeg\" "
        "Item:Length=\"" + std::to_string(gainmap_jpeg_size) + "\"/>"
        "</rdf:li>"
        "</rdf:Seq></Container:Directory>"
        "</rdf:Description></rdf:RDF></x:xmpmeta>";

    std::vector<uint8_t> p;
    p.reserve(sizeof(kXmpHdr) + xml.size());
    p.insert(p.end(), kXmpHdr, kXmpHdr + sizeof(kXmpHdr));  // includes NUL
    append_str(p, xml);
    return p;
}

inline std::vector<uint8_t> build_gainmap_xmp_payload(float max_stops) {
    static constexpr char kXmpHdr[] = "http://ns.adobe.com/xap/1.0/";
    char max_buf[32];
    std::snprintf(max_buf, sizeof(max_buf), "%.6f", static_cast<double>(std::clamp(max_stops, 0.25f, 4.0f)));
    std::string xml =
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"FilmBox UltraHDR\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\" "
        "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" "
        "hdrgm:Version=\"1.0\" "
        "hdrgm:GainMapMin=\"0\" "
        "hdrgm:GainMapMax=\"" + std::string(max_buf) + "\" "
        "hdrgm:Gamma=\"1\" "
        "hdrgm:OffsetSDR=\"0.015625\" "
        "hdrgm:OffsetHDR=\"0.015625\" "
        "hdrgm:HDRCapacityMin=\"0\" "
        "hdrgm:HDRCapacityMax=\"" + std::string(max_buf) + "\" "
        "hdrgm:BaseRenditionIsHDR=\"False\"/>"
        "</rdf:RDF></x:xmpmeta>";

    std::vector<uint8_t> p;
    p.reserve(sizeof(kXmpHdr) + xml.size());
    p.insert(p.end(), kXmpHdr, kXmpHdr + sizeof(kXmpHdr));  // includes NUL
    append_str(p, xml);
    return p;
}

inline std::vector<uint8_t> build_mpf_payload(uint32_t primary_size,
                                              uint32_t gainmap_size,
                                              uint32_t gainmap_rel_offset) {
    // CIPA DC-007 MPF APP2 payload (86 bytes total):
    //   "MPF\0" (4 B) + TIFF BE header (8 B) + IFD count(2) + 3 entries(36) + nextIFD(4) + 2 MPEntries(32)
    std::vector<uint8_t> p;
    p.reserve(86u);
    p.push_back('M'); p.push_back('P'); p.push_back('F'); p.push_back(0x00u);

    // Big-endian TIFF header (offset 0 for all MPF offsets!)
    p.push_back('M'); p.push_back('M');
    push_u16_be(p, 0x002Au);
    push_u32_be(p, 8u);  // IFD0 offset

    // IFD0: 3 tags
    push_u16_be(p, 3u);

    // Tag 0xB000: MPFVersion = "0100" (UNDEFINED, count 4, inline)
    push_u16_be(p, 0xB000u);
    push_u16_be(p, 7u);
    push_u32_be(p, 4u);
    p.push_back('0'); p.push_back('1'); p.push_back('0'); p.push_back('0');

    // Tag 0xB001: NumberOfImages = 2 (LONG, count 1, inline)
    push_u16_be(p, 0xB001u);
    push_u16_be(p, 4u);
    push_u32_be(p, 1u);
    push_u32_be(p, 2u);

    // Tag 0xB002: MPEntry (UNDEFINED, count 32, offset = 50 from TIFF header)
    push_u16_be(p, 0xB002u);
    push_u16_be(p, 7u);
    push_u32_be(p, 32u);
    push_u32_be(p, 50u);

    // Next IFD offset = 0
    push_u32_be(p, 0u);

    // MPEntry 0: Primary baseline SDR image
    push_u32_be(p, 0x00030000u);
    push_u32_be(p, primary_size);
    push_u32_be(p, 0u);
    push_u32_be(p, 0u);

    // MPEntry 1: Secondary Gain Map image
    push_u32_be(p, 0x00000000u);
    push_u32_be(p, gainmap_size);
    push_u32_be(p, gainmap_rel_offset);
    push_u32_be(p, 0u);
    return p;
}

}  // namespace hdr_detail

// Fast multi-threaded exact box-average downsample of an RGB888 image to (gw, gh)
// (used to snapshot 1/4-scale pre-LUT raw0 before render_lut() mutates `img` in-place).
inline RgbImage downsample_rgb_box(const RgbImage &src, uint32_t gw, uint32_t gh, int threads = 4) {
    RgbImage dst;
    if (src.empty() || gw == 0u || gh == 0u) return dst;
    dst.w = gw;
    dst.h = gh;
    dst.pixels.resize(static_cast<size_t>(gw) * gh * 3u);

    const uint8_t *sbase = src.pixels.data();
    const size_t sstride = static_cast<size_t>(src.w) * 3u;
    const int nthreads = std::clamp(threads, 1, 4);
    const bool exact_4x4 = (src.w == gw * 4u && src.h == gh * 4u);

    auto worker = [&](uint32_t gy0, uint32_t gy1) {
        if (exact_4x4) {
            for (uint32_t gy = gy0; gy < gy1; ++gy) {
                const uint8_t *r0 = sbase + static_cast<size_t>(gy * 4u) * sstride;
                const uint8_t *r1 = r0 + sstride;
                const uint8_t *r2 = r1 + sstride;
                const uint8_t *r3 = r2 + sstride;
                uint8_t *drow = dst.pixels.data() + static_cast<size_t>(gy) * gw * 3u;
                for (uint32_t gx = 0; gx < gw; ++gx) {
                    const uint32_t sr =
                        static_cast<uint32_t>(r0[0]) + r0[3] + r0[6] + r0[9] +
                        r1[0] + r1[3] + r1[6] + r1[9] +
                        r2[0] + r2[3] + r2[6] + r2[9] +
                        r3[0] + r3[3] + r3[6] + r3[9];
                    const uint32_t sg =
                        static_cast<uint32_t>(r0[1]) + r0[4] + r0[7] + r0[10] +
                        r1[1] + r1[4] + r1[7] + r1[10] +
                        r2[1] + r2[4] + r2[7] + r2[10] +
                        r3[1] + r3[4] + r3[7] + r3[10];
                    const uint32_t sb =
                        static_cast<uint32_t>(r0[2]) + r0[5] + r0[8] + r0[11] +
                        r1[2] + r1[5] + r1[8] + r1[11] +
                        r2[2] + r2[5] + r2[8] + r2[11] +
                        r3[2] + r3[5] + r3[8] + r3[11];
                    drow[0] = static_cast<uint8_t>((sr + 8u) >> 4);
                    drow[1] = static_cast<uint8_t>((sg + 8u) >> 4);
                    drow[2] = static_cast<uint8_t>((sb + 8u) >> 4);
                    r0 += 12; r1 += 12; r2 += 12; r3 += 12;
                    drow += 3;
                }
            }
            return;
        }
        for (uint32_t gy = gy0; gy < gy1; ++gy) {
            const uint32_t sy0 = static_cast<uint32_t>(static_cast<uint64_t>(gy) * src.h / gh);
            const uint32_t sy1 = std::min(src.h,
                                          std::max(sy0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(gy + 1u) * src.h / gh)));
            uint8_t *drow = dst.pixels.data() + static_cast<size_t>(gy) * gw * 3u;
            for (uint32_t gx = 0; gx < gw; ++gx) {
                const uint32_t sx0 = static_cast<uint32_t>(static_cast<uint64_t>(gx) * src.w / gw);
                const uint32_t sx1 = std::min(src.w,
                                              std::max(sx0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(gx + 1u) * src.w / gw)));
                uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                for (uint32_t sy = sy0; sy < sy1; ++sy) {
                    const uint8_t *p = sbase + static_cast<size_t>(sy) * sstride + static_cast<size_t>(sx0) * 3u;
                    for (uint32_t sx = sx0; sx < sx1; ++sx) {
                        sr += p[0];
                        sg += p[1];
                        sb += p[2];
                        p += 3;
                        ++cnt;
                    }
                }
                const uint32_t half = cnt / 2u;
                drow[gx * 3 + 0] = static_cast<uint8_t>((sr + half) / cnt);
                drow[gx * 3 + 1] = static_cast<uint8_t>((sg + half) / cnt);
                drow[gx * 3 + 2] = static_cast<uint8_t>((sb + half) / cnt);
            }
        }
    };

    if (nthreads <= 1 || gh < 64u) {
        worker(0u, gh);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads - 1));
        for (int t = 0; t < nthreads - 1; ++t) {
            uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * gh / nthreads);
            uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * gh / nthreads);
            pool.emplace_back(worker, y0, y1);
        }
        worker(static_cast<uint32_t>(static_cast<uint64_t>(nthreads - 1) * gh / nthreads), gh);
        for (auto &th : pool) th.join();
    }
    return dst;
}

// Smoothly suppress (zero out) HDR Gain Map pixels covered by a full-resolution rectangle
// (e.g. Quartz Date Stamp ROI) so burned-in SDR imprint digits never glow in iPhone OLED HDR.
inline void suppress_gain_map_rect(GainMapResult &gm,
                                   uint32_t full_w,
                                   uint32_t full_h,
                                   int x0,
                                   int y0,
                                   int x1,
                                   int y1) noexcept {
    if (gm.gray.empty() || gm.w == 0u || gm.h == 0u || full_w == 0u || full_h == 0u ||
        x1 <= x0 || y1 <= y0) {
        return;
    }
    const double sx = static_cast<double>(gm.w) / static_cast<double>(full_w);
    const double sy = static_cast<double>(gm.h) / static_cast<double>(full_h);
    const int gx0 = std::clamp(static_cast<int>(std::floor(x0 * sx)) - 1, 0, static_cast<int>(gm.w));
    const int gy0 = std::clamp(static_cast<int>(std::floor(y0 * sy)) - 1, 0, static_cast<int>(gm.h));
    const int gx1 = std::clamp(static_cast<int>(std::ceil(x1 * sx)) + 1, 0, static_cast<int>(gm.w));
    const int gy1 = std::clamp(static_cast<int>(std::ceil(y1 * sy)) + 1, 0, static_cast<int>(gm.h));
    constexpr int kFeather = 2;
    const int fx0 = std::max(0, gx0 - kFeather);
    const int fy0 = std::max(0, gy0 - kFeather);
    const int fx1 = std::min(static_cast<int>(gm.w), gx1 + kFeather);
    const int fy1 = std::min(static_cast<int>(gm.h), gy1 + kFeather);

    for (int gy = fy0; gy < fy1; ++gy) {
        uint8_t *row = gm.gray.data() + static_cast<size_t>(gy) * gm.w;
        int dy = 0;
        if (gy < gy0) dy = gy0 - gy;
        else if (gy >= gy1) dy = gy - (gy1 - 1);
        for (int gx = fx0; gx < fx1; ++gx) {
            int dx = 0;
            if (gx < gx0) dx = gx0 - gx;
            else if (gx >= gx1) dx = gx - (gx1 - 1);
            const int d = std::max(dx, dy);
            if (d <= 0) {
                row[gx] = 0u;
            } else {
                const float w = static_cast<float>(d) / static_cast<float>(kFeather + 1);
                row[gx] = static_cast<uint8_t>(std::lround(static_cast<float>(row[gx]) * w));
            }
        }
    }
    uint64_t sum = 0;
    for (uint8_t v : gm.gray) sum += v;
    gm.mean_gain = gm.gray.empty() ? 0.0f : (static_cast<float>(sum) / static_cast<float>(gm.gray.size()));
}

// Optional creative mode (`settings.date_stamp_hdr_glow = true`):
// Preserves existing scene HDR gain under the date stamp AND injects a crisp 7-segment LED glow
// (+1.25 stops on dark/mid backgrounds, tapered on bright backgrounds) directly along the numeral
// strokes so Quartz Date digits emit authentic glowing red-orange LED light on iPhone OLED HDR
// (even on dark/indoor scenes that otherwise have zero scene highlights!).
inline void inject_date_stamp_hdr_glow(GainMapResult &gm,
                                       uint32_t full_w,
                                       uint32_t full_h,
                                       const uint8_t *core_mask,
                                       int mask_x0,
                                       int mask_y0,
                                       int mask_w,
                                       int mask_h,
                                       float bg_luma) {
    if (full_w == 0u || full_h == 0u || !core_mask || mask_w <= 0 || mask_h <= 0) return;

    const float led_stops = 1.25f * std::clamp(1.15f - bg_luma * 0.85f, 0.45f, 1.0f);
    if (gm.gray.empty() || gm.w == 0u || gm.h == 0u) {
        gm.w = std::max<uint32_t>(32u, full_w / 4u);
        gm.h = std::max<uint32_t>(24u, full_h / 4u);
        gm.gray.assign(static_cast<size_t>(gm.w) * gm.h, 0u);
        gm.max_stops = led_stops;
    } else if (gm.max_stops < led_stops) {
        const float rescale = (gm.max_stops > 0.01f) ? (gm.max_stops / led_stops) : 0.0f;
        for (uint8_t &v : gm.gray) {
            v = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(static_cast<float>(v) * rescale)), 0, 255));
        }
        gm.max_stops = led_stops;
    }

    const double sx = static_cast<double>(gm.w) / static_cast<double>(full_w);
    const double sy = static_cast<double>(gm.h) / static_cast<double>(full_h);
    const double inv_sx = static_cast<double>(full_w) / static_cast<double>(gm.w);
    const double inv_sy = static_cast<double>(full_h) / static_cast<double>(gm.h);

    const int gx0 = std::clamp(static_cast<int>(std::floor(mask_x0 * sx)), 0, static_cast<int>(gm.w));
    const int gy0 = std::clamp(static_cast<int>(std::floor(mask_y0 * sy)), 0, static_cast<int>(gm.h));
    const int gx1 = std::clamp(static_cast<int>(std::ceil((mask_x0 + mask_w) * sx)), 0, static_cast<int>(gm.w));
    const int gy1 = std::clamp(static_cast<int>(std::ceil((mask_y0 + mask_h) * sy)), 0, static_cast<int>(gm.h));
    const float inv_max = 255.0f / std::max(0.25f, gm.max_stops);

    for (int gy = gy0; gy < gy1; ++gy) {
        const int fy0 = std::max(mask_y0, static_cast<int>(std::floor(gy * inv_sy)));
        const int fy1 = std::min(mask_y0 + mask_h, std::max(fy0 + 1, static_cast<int>(std::ceil((gy + 1) * inv_sy))));
        uint8_t *row = gm.gray.data() + static_cast<size_t>(gy) * gm.w;
        for (int gx = gx0; gx < gx1; ++gx) {
            const int fx0 = std::max(mask_x0, static_cast<int>(std::floor(gx * inv_sx)));
            const int fx1 = std::min(mask_x0 + mask_w, std::max(fx0 + 1, static_cast<int>(std::ceil((gx + 1) * inv_sx))));
            uint32_t sum_m = 0, cnt = 0;
            for (int fy = fy0; fy < fy1; ++fy) {
                const uint8_t *mrow = core_mask + static_cast<size_t>(fy - mask_y0) * static_cast<size_t>(mask_w);
                for (int fx = fx0; fx < fx1; ++fx) {
                    sum_m += mrow[fx - mask_x0];
                    ++cnt;
                }
            }
            if (cnt == 0u) continue;
            const float cov = static_cast<float>(sum_m) / (static_cast<float>(cnt) * 255.0f);
            if (cov <= 0.04f) continue;
            // Boost core stroke coverage slightly so crisp 7-segment bars hit full LED intensity
            const float eff = std::min(1.0f, cov * 1.25f);
            const uint8_t q = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(led_stops * eff * inv_max)), 0, 255));
            if (q > row[gx]) row[gx] = q;
        }
    }

    uint64_t sum = 0;
    for (uint8_t v : gm.gray) sum += v;
    gm.mean_gain = gm.gray.empty() ? 0.0f : (static_cast<float>(sum) / static_cast<float>(gm.gray.size()));
}

// Snapshot the guide before stamping the full-size JPEG. The HDR computation
// then needs only thumbnails and can run alongside primary JPEG encoding.
inline RgbImage make_hdr_guide(const RgbImage &sdr_full, const RgbImage &dark_small, double actual_stops) {
    if (sdr_full.empty()) return {};
    const bool has_bracket = !dark_small.empty() && actual_stops >= 0.6;
    const uint32_t gw = has_bracket ? dark_small.w : std::max<uint32_t>(32u, sdr_full.w / 4u);
    const uint32_t gh = has_bracket ? dark_small.h : std::max<uint32_t>(24u, sdr_full.h / 4u);
    return downsample_rgb_box(sdr_full, gw, gh, 4);
}

// Compute an aligned, edge-preserving 1/4-scale grayscale HDR Gain Map from:
//   - `sdr_small`: graded SDR guide before stamping
//   - `raw0_small`: pre-LUT / pre-halation 1/4-scale 0 EV image (same ISP domain as `dark_small`)
//   - `dark_small`: optional aligned-size -2 EV dark bracket frame
//   - `is_film_lut`: gently caps film headroom (~1.65 stops vs 2.0 stops) for natural analog sheen.
// Returns an empty Gain Map (`gray.empty()`) when the scene has no genuine HDR highlights (< 0.22 stops)
// so standard SDR indoor/dark shots stay pure baseline SDR without triggering bogus HDR mode.
inline GainMapResult compute_hdr_gain_map_from_guide(const RgbImage &sdr_small,
                                                     const RgbImage &dark_small,
                                                     double actual_stops,
                                                     const RgbImage &raw0_small,
                                                     bool is_film_lut) {
    GainMapResult res;
    if (sdr_small.empty()) return res;

    const uint32_t gw = sdr_small.w, gh = sdr_small.h;
    const bool has_bracket = !dark_small.empty() && actual_stops >= 0.6 &&
                             dark_small.w == gw && dark_small.h == gh;
    const size_t total = static_cast<size_t>(gw) * gh;
    res.w = gw;
    res.h = gh;
    res.used_bracket = has_bracket;

    // 1. Select pre-LUT raw0 reference (falls back to sdr_small if omitted)
    const bool has_raw0 = (!raw0_small.empty() && raw0_small.w == gw && raw0_small.h == gh);
    const RgbImage &ref_small = has_raw0 ? raw0_small : sdr_small;

    // Keep the graded SDR luma separate for the dark guard. Reuse the filter
    // guide's storage for 0 EV alignment first, avoiding an extra full map.
    std::vector<float> sdr_luma(total);
    std::vector<float> guide(has_bracket ? total : 0u);
    for (size_t i = 0; i < total; ++i) {
        const uint8_t *sp = sdr_small.pixels.data() + i * 3u;
        sdr_luma[i] = (0.299f * sp[0] + 0.587f * sp[1] + 0.114f * sp[2]) * (1.0f / 255.0f);
    }

    const auto &isp_lin = hdr_detail::isp_to_linear_lut();
    const auto &srgb_lin = hdr_detail::srgb_to_linear_lut();
    // Use exact IMX219 ISP inverse gamma when we have real raw0+dark ISP frames; otherwise sRGB linear
    const auto &eval_lin = has_raw0 ? isp_lin : srgb_lin;

    const float kCapStops = has_bracket
                                ? (is_film_lut ? 1.65f : 2.00f)
                                : (is_film_lut ? 1.15f : 1.35f);

    std::vector<float> log2_gain(total, 0.0f);

    if (has_bracket) {
        // 2. Coarse-to-fine global translation alignment of handheld -2 EV bracket
        std::vector<float> dark_gray(total);
        for (size_t i = 0; i < total; ++i) {
            const uint8_t *rp = ref_small.pixels.data() + i * 3u;
            guide[i] = 0.299f * rp[0] + 0.587f * rp[1] + 0.114f * rp[2];
            const uint8_t *dp = dark_small.pixels.data() + i * 3u;
            dark_gray[i] = 0.299f * dp[0] + 0.587f * dp[1] + 0.114f * dp[2];
        }
        int dx = 0, dy = 0;
        hdr_detail::estimate_bracket_shift(guide, dark_gray, gw, gh, dx, dy);
        guide = sdr_luma;
        res.shift_x = dx;
        res.shift_y = dy;

        // 3. Empirical residual ratio calibration in invISP linear space (absorbs minor ce_enable / flicker drift)
        const double nom_ratio = std::pow(2.0, std::clamp(actual_stops, 0.6, 3.0));
        double eff_ratio = nom_ratio;
        {
            std::vector<float> cal_ratios;
            cal_ratios.reserve(total / 8u);
            const uint32_t stride_step = (total > 65536u) ? 2u : 1u;
            for (uint32_t gy = 0; gy < gh; gy += stride_step) {
                const int sy = static_cast<int>(gy) + dy;
                if (sy < 0 || sy >= static_cast<int>(gh)) continue;
                for (uint32_t gx = 0; gx < gw; gx += stride_step) {
                    const int sx = static_cast<int>(gx) + dx;
                    if (sx < 0 || sx >= static_cast<int>(gw)) continue;
                    const uint8_t *rp = ref_small.pixels.data() + (static_cast<size_t>(gy) * gw + gx) * 3u;
                    const uint8_t *dp = dark_small.pixels.data() + (static_cast<size_t>(sy) * gw + static_cast<size_t>(sx)) * 3u;
                    const float y_r0 = 0.2126f * eval_lin[rp[0]] + 0.7152f * eval_lin[rp[1]] + 0.0722f * eval_lin[rp[2]];
                    const float y_dk = 0.2126f * eval_lin[dp[0]] + 0.7152f * eval_lin[dp[1]] + 0.0722f * eval_lin[dp[2]];
                    if (y_r0 >= 0.18f && y_r0 <= 0.72f && y_dk >= 0.02f) {
                        cal_ratios.push_back(y_r0 / y_dk);
                    }
                }
            }
            if (cal_ratios.size() >= 200u) {
                const size_t mid = cal_ratios.size() / 2u;
                std::nth_element(cal_ratios.begin(), cal_ratios.begin() + static_cast<ptrdiff_t>(mid), cal_ratios.end());
                eff_ratio = std::clamp(static_cast<double>(cal_ratios[mid]), 0.80 * nom_ratio, 1.25 * nom_ratio);
            }
        }
        res.eff_exp_ratio = static_cast<float>(eff_ratio);

        // 4. Physically-grounded highlight gain strictly gated on near-clipped/clipped raw0 pixels
        auto band_worker = [&](uint32_t gy0, uint32_t gy1) {
            for (uint32_t gy = gy0; gy < gy1; ++gy) {
                const int sy = static_cast<int>(gy) + dy;
                if (sy < 0 || sy >= static_cast<int>(gh)) continue;
                for (uint32_t gx = 0; gx < gw; ++gx) {
                    const int sx = static_cast<int>(gx) + dx;
                    if (sx < 0 || sx >= static_cast<int>(gw)) continue;
                    const size_t idx = static_cast<size_t>(gy) * gw + gx;
                    const uint8_t *rp = ref_small.pixels.data() + idx * 3u;
                    const float lr = eval_lin[rp[0]];
                    const float lg = eval_lin[rp[1]];
                    const float lb = eval_lin[rp[2]];
                    const float y_r0 = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
                    const float max_r0 = std::max({lr, lg, lb});
                    const float raw_driver = std::max(y_r0, max_r0 * 0.90f);

                    // Gate strictly on near-clipped / clipped highlights (isp_lin 0.62..0.92 ~ u8 228..250):
                    // unclipped skin, walls, paper napkins, and halation-lifted dark borders stay strictly 0!
                    const float w_hi = hdr_detail::smoothstep(0.62f, 0.92f, raw_driver);
                    if (w_hi <= 0.001f) continue;

                    const uint8_t *dp = dark_small.pixels.data() + (static_cast<size_t>(sy) * gw + static_cast<size_t>(sx)) * 3u;
                    const float dlr = eval_lin[dp[0]];
                    const float dlg = eval_lin[dp[1]];
                    const float dlb = eval_lin[dp[2]];
                    const float y_dk = 0.2126f * dlr + 0.7152f * dlg + 0.0722f * dlb;
                    // Flat clipped SDR gives the guided filter no interior edges.
                    // Extend its range with aligned linear dark-frame detail only
                    // near clipping, keeping the SDR contours at the boundaries.
                    guide[idx] += 0.5f * w_hi * y_dk;
                    const float max_dk = std::max({dlr, dlg, dlb});
                    const float y_hdr = std::max(y_r0, std::max(y_dk, max_dk * 0.85f) * static_cast<float>(eff_ratio));
                    const float raw_stops = std::log2((y_hdr + hdr_detail::kHdrOffset) / (y_r0 + hdr_detail::kHdrOffset));
                    log2_gain[idx] = std::clamp(raw_stops * w_hi, 0.0f, kCapStops);
                }
            }
        };

        if (gh < 64u) {
            band_worker(0u, gh);
        } else {
            std::array<std::thread, 3> pool;
            for (int t = 0; t < 3; ++t) {
                uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * gh / 4u);
                uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * gh / 4u);
                pool[static_cast<size_t>(t)] = std::thread(band_worker, y0, y1);
            }
            band_worker(static_cast<uint32_t>(static_cast<uint64_t>(3) * gh / 4u), gh);
            for (auto &th : pool) th.join();
        }
    } else {
        // Single-shot fallback (only genuine clipped/specular peaks get gentle HDR sheen)
        for (size_t i = 0; i < total; ++i) {
            const uint8_t *rp = ref_small.pixels.data() + i * 3u;
            const float lr = eval_lin[rp[0]];
            const float lg = eval_lin[rp[1]];
            const float lb = eval_lin[rp[2]];
            const float y_r0 = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
            const float max_r0 = std::max({lr, lg, lb});
            const float raw_driver = std::max(y_r0, max_r0 * 0.90f);
            const float w_hi = hdr_detail::smoothstep(0.76f, 0.98f, raw_driver);
            log2_gain[i] = w_hi * w_hi * kCapStops;
        }
    }

    // 5. Preserve fine bracket texture. Single-shot uses the original SDR-only filter.
    const int gf_r = (gw >= 400u) ? (has_bracket ? 2 : 3) : 1;
    std::vector<float> filtered = hdr_detail::guided_filter_gray(
        has_bracket ? guide : sdr_luma, log2_gain, gw, gh, gf_r, has_bracket ? 0.001f : 0.003f);

    // Clamp & dark-area guard (final SDR luma < 0.35 sRGB = 89/255 strictly stays 0.0 stops!)
    std::vector<float> pos_vals;
    pos_vals.reserve(total / 8u);
    for (size_t i = 0; i < total; ++i) {
        const float dark_guard = hdr_detail::smoothstep(0.35f, 0.72f, sdr_luma[i]);
        const float v = std::clamp(filtered[i], 0.0f, kCapStops) * dark_guard;
        filtered[i] = v;
        if (v > 0.05f) pos_vals.push_back(v);
    }

    // 6. Robust post-filter headroom (99.8th percentile); skip Gain Map completely on pure SDR scenes!
    if (pos_vals.size() < 16u) {
        return res;  // empty gray => save clean SDR JPEG
    }
    const size_t k998 = std::min(pos_vals.size() - 1u,
                                 static_cast<size_t>(0.998 * static_cast<double>(pos_vals.size() - 1u)));
    std::nth_element(pos_vals.begin(), pos_vals.begin() + static_cast<ptrdiff_t>(k998), pos_vals.end());
    const float p998 = pos_vals[k998];
    if (p998 < 0.22f) {
        return res;  // negligible headroom => save clean SDR JPEG
    }

    const float max_stops = std::clamp(p998, 0.50f, kCapStops);
    res.max_stops = max_stops;

    res.gray.resize(total);
    const float inv_max = 255.0f / max_stops;
    uint64_t sum = 0;
    for (size_t i = 0; i < total; ++i) {
        const int q = static_cast<int>(std::lround(filtered[i] * inv_max));
        const uint8_t v = static_cast<uint8_t>(std::clamp(q, 0, 255));
        res.gray[i] = v;
        sum += v;
    }
    res.mean_gain = total > 0 ? (static_cast<float>(sum) / static_cast<float>(total)) : 0.0f;
    return res;
}

inline GainMapResult compute_hdr_gain_map(const RgbImage &sdr_full,
                                          const RgbImage &dark_small,
                                          double actual_stops,
                                          const RgbImage &raw0_small,
                                          bool is_film_lut = false) {
    return compute_hdr_gain_map_from_guide(make_hdr_guide(sdr_full, dark_small, actual_stops),
                                           dark_small, actual_stops, raw0_small, is_film_lut);
}

// Backward-compatible 3-argument overload (used by legacy callers & unit tests without separate raw0_small).
inline GainMapResult compute_hdr_gain_map(const RgbImage &sdr_full,
                                          const RgbImage &dark_small,
                                          double actual_stops) {
    RgbImage empty_raw;
    return compute_hdr_gain_map(sdr_full, dark_small, actual_stops, empty_raw, /*is_film_lut=*/false);
}

// Assemble a fully compliant dual-standard ISO 21496-1 + CIPA MPF + Ultra HDR (hdrgm) JPEG
// from an encoded SDR primary JPEG and an encoded grayscale Gain Map JPEG.
inline std::vector<uint8_t> assemble_ultrahdr_jpeg(const std::vector<uint8_t> &primary_jpg,
                                                   const std::vector<uint8_t> &gainmap_jpg,
                                                   float max_stops) {
    if (primary_jpg.size() < 4u || primary_jpg[0] != 0xFFu || primary_jpg[1] != 0xD8u ||
        gainmap_jpg.size() < 4u || gainmap_jpg[0] != 0xFFu || gainmap_jpg[1] != 0xD8u) {
        return primary_jpg;
    }

    // 1. Build decorated secondary Gain Map JPEG (inject APP1 hdrgm XMP + APP2 ISO 21496-1 full metadata)
    const size_t gm_ins = hdr_detail::jpeg_metadata_insert_pos(gainmap_jpg);
    const auto gm_xmp = hdr_detail::build_gainmap_xmp_payload(max_stops);
    const auto gm_iso = hdr_detail::build_iso21496_gainmap_payload(max_stops);

    std::vector<uint8_t> gm_final;
    gm_final.reserve(gainmap_jpg.size() + gm_xmp.size() + gm_iso.size() + 16u);
    gm_final.insert(gm_final.end(), gainmap_jpg.begin(), gainmap_jpg.begin() + static_cast<ptrdiff_t>(gm_ins));
    hdr_detail::append_marker(gm_final, 0xE1u, gm_xmp);
    hdr_detail::append_marker(gm_final, 0xE2u, gm_iso);
    gm_final.insert(gm_final.end(), gainmap_jpg.begin() + static_cast<ptrdiff_t>(gm_ins), gainmap_jpg.end());

    // 2. Compute exact primary size and MPF TIFF-header-relative offset to secondary Gain Map SOI!
    const size_t pri_ins = hdr_detail::jpeg_metadata_insert_pos(primary_jpg);
    const auto pri_xmp = hdr_detail::build_primary_xmp_payload(gm_final.size());
    const auto pri_iso = hdr_detail::build_iso21496_primary_payload();

    const size_t pri_xmp_seg_bytes = 4u + pri_xmp.size();
    const size_t pri_iso_seg_bytes = 4u + pri_iso.size();
    constexpr size_t kMpfPayloadBytes = 86u;
    constexpr size_t kMpfSegBytes = 4u + kMpfPayloadBytes;  // 90 bytes

    // Byte offset in final file where MPF's TIFF header ("MM\x00\x2a") begins:
    //   pri_ins + pri_xmp_seg_bytes + pri_iso_seg_bytes + 4 (FF E2 len) + 4 ("MPF\0")
    const size_t mpf_tiff_file_offset = pri_ins + pri_xmp_seg_bytes + pri_iso_seg_bytes + 8u;
    const size_t primary_total_bytes = primary_jpg.size() + pri_xmp_seg_bytes + pri_iso_seg_bytes + kMpfSegBytes;
    const uint32_t gainmap_rel_offset = static_cast<uint32_t>(primary_total_bytes - mpf_tiff_file_offset);

    const auto pri_mpf = hdr_detail::build_mpf_payload(static_cast<uint32_t>(primary_total_bytes),
                                                       static_cast<uint32_t>(gm_final.size()),
                                                       gainmap_rel_offset);

    // 3. Emit complete Ultra HDR JPEG: [Primary + XMP + ISO21496-1 + MPF] + [GainMap + XMP + ISO21496-1]
    std::vector<uint8_t> out;
    out.reserve(primary_total_bytes + gm_final.size());
    out.insert(out.end(), primary_jpg.begin(), primary_jpg.begin() + static_cast<ptrdiff_t>(pri_ins));
    hdr_detail::append_marker(out, 0xE1u, pri_xmp);
    hdr_detail::append_marker(out, 0xE2u, pri_iso);
    hdr_detail::append_marker(out, 0xE2u, pri_mpf);
    out.insert(out.end(), primary_jpg.begin() + static_cast<ptrdiff_t>(pri_ins), primary_jpg.end());
    out.insert(out.end(), gm_final.begin(), gm_final.end());
    return out;
}

// Lossless binary PPM (P6) writer for temporary HDR raw diagnostics (zero external dependencies).
inline void write_ppm_p6(const RgbImage &img, const std::filesystem::path &path) {
    if (img.empty()) {
        throw std::runtime_error("write_ppm_p6: empty image");
    }
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("write_ppm_p6: failed to open " + path.string());
    }
    const std::string hdr = "P6\n" + std::to_string(img.w) + " " + std::to_string(img.h) + "\n255\n";
    out.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    const size_t nbytes = static_cast<size_t>(img.w) * img.h * 3u;
    out.write(reinterpret_cast<const char *>(img.pixels.data()), static_cast<std::streamsize>(nbytes));
    if (!out) {
        throw std::runtime_error("write_ppm_p6: write failed for " + path.string());
    }
}

struct HdrRawDiagStats {
    uint64_t total_px = 0;
    double clipped_r250_pct = 0.0;
    double clipped_g250_pct = 0.0;
    double clipped_b250_pct = 0.0;
    double clipped_any250_pct = 0.0;
    double clipped_all250_pct = 0.0;
    double clipped_any254_pct = 0.0;
    double raw0_mean_luma = 0.0;
    double dark_mean_luma = 0.0;

    size_t mid_samples = 0;
    double eff_ratio_mid_p10 = 0.0;
    double eff_ratio_mid_p50 = 0.0;
    double eff_ratio_mid_p90 = 0.0;

    size_t hi_samples = 0;
    double eff_ratio_hi_p10 = 0.0;
    double eff_ratio_hi_p50 = 0.0;
    double eff_ratio_hi_p90 = 0.0;

    size_t nearwhite_samples = 0;
    double y_dark_nearwhite_p50 = 0.0;
    double y_dark_nearwhite_p90 = 0.0;
};

// Compute pre-LUT 0 EV clipping statistics and empirical 0 EV / -2 EV luminance ratios
// for HDR calibration diagnostics (called ONLY when FILMBOX_DUMP_HDR_RAW is enabled).
inline HdrRawDiagStats compute_hdr_raw_diag_stats(const RgbImage &raw0_full,
                                                  const RgbImage &dark_small) {
    HdrRawDiagStats st;
    if (raw0_full.empty()) return st;

    const size_t n_px = static_cast<size_t>(raw0_full.w) * raw0_full.h;
    st.total_px = static_cast<uint64_t>(n_px);
    uint64_t c_r250 = 0, c_g250 = 0, c_b250 = 0, c_any250 = 0, c_all250 = 0, c_any254 = 0;
    double luma_sum = 0.0;
    const uint8_t *p = raw0_full.pixels.data();
    for (size_t i = 0; i < n_px; ++i) {
        const uint8_t r = p[0], g = p[1], b = p[2];
        p += 3;
        if (r >= 250u) ++c_r250;
        if (g >= 250u) ++c_g250;
        if (b >= 250u) ++c_b250;
        const uint8_t mx = std::max({r, g, b});
        const uint8_t mn = std::min({r, g, b});
        if (mx >= 250u) ++c_any250;
        if (mn >= 250u) ++c_all250;
        if (mx >= 254u) ++c_any254;
        luma_sum += 0.299 * r + 0.587 * g + 0.114 * b;
    }
    const double inv_n = 100.0 / static_cast<double>(n_px);
    st.clipped_r250_pct = static_cast<double>(c_r250) * inv_n;
    st.clipped_g250_pct = static_cast<double>(c_g250) * inv_n;
    st.clipped_b250_pct = static_cast<double>(c_b250) * inv_n;
    st.clipped_any250_pct = static_cast<double>(c_any250) * inv_n;
    st.clipped_all250_pct = static_cast<double>(c_all250) * inv_n;
    st.clipped_any254_pct = static_cast<double>(c_any254) * inv_n;
    st.raw0_mean_luma = luma_sum / static_cast<double>(n_px);

    if (dark_small.empty()) return st;

    const auto &lin = hdr_detail::srgb_to_linear_lut();
    const uint32_t gw = dark_small.w;
    const uint32_t gh = dark_small.h;
    const size_t g_total = static_cast<size_t>(gw) * gh;
    std::vector<float> mid_ratios;
    std::vector<float> hi_ratios;
    std::vector<float> nw_ydark;
    mid_ratios.reserve(g_total / 4u);
    hi_ratios.reserve(g_total / 8u);
    nw_ydark.reserve(g_total / 16u);

    const uint8_t *sbase = raw0_full.pixels.data();
    const size_t sstride = static_cast<size_t>(raw0_full.w) * 3u;
    double dark_luma_sum = 0.0;

    for (uint32_t gy = 0; gy < gh; ++gy) {
        const uint32_t sy0 = static_cast<uint32_t>(static_cast<uint64_t>(gy) * raw0_full.h / gh);
        const uint32_t sy1 = std::min(raw0_full.h, std::max(sy0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(gy + 1u) * raw0_full.h / gh)));
        for (uint32_t gx = 0; gx < gw; ++gx) {
            const uint32_t sx0 = static_cast<uint32_t>(static_cast<uint64_t>(gx) * raw0_full.w / gw);
            const uint32_t sx1 = std::min(raw0_full.w, std::max(sx0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(gx + 1u) * raw0_full.w / gw)));
            uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (uint32_t sy = sy0; sy < sy1; ++sy) {
                const uint8_t *row = sbase + static_cast<size_t>(sy) * sstride + static_cast<size_t>(sx0) * 3u;
                for (uint32_t sx = sx0; sx < sx1; ++sx) {
                    sr += row[0];
                    sg += row[1];
                    sb += row[2];
                    row += 3;
                    ++cnt;
                }
            }
            const uint8_t r8 = static_cast<uint8_t>((sr + cnt / 2u) / cnt);
            const uint8_t g8 = static_cast<uint8_t>((sg + cnt / 2u) / cnt);
            const uint8_t b8 = static_cast<uint8_t>((sb + cnt / 2u) / cnt);

            const uint8_t *dp = dark_small.pixels.data() + (static_cast<size_t>(gy) * gw + gx) * 3u;
            dark_luma_sum += 0.299 * dp[0] + 0.587 * dp[1] + 0.114 * dp[2];

            const float y0 = 0.2126f * lin[r8] + 0.7152f * lin[g8] + 0.0722f * lin[b8];
            const float yd = 0.2126f * lin[dp[0]] + 0.7152f * lin[dp[1]] + 0.0722f * lin[dp[2]];

            if (y0 >= 0.25f && y0 <= 0.65f && yd >= 0.02f) {
                mid_ratios.push_back(y0 / yd);
            } else if (y0 > 0.65f && y0 <= 0.85f && yd >= 0.05f) {
                hi_ratios.push_back(y0 / yd);
            }
            const uint8_t mx8 = std::max({r8, g8, b8});
            const uint8_t mn8 = std::min({r8, g8, b8});
            if (mx8 >= 238u && mx8 <= 248u && mn8 >= 220u) {
                nw_ydark.push_back(yd);
            }
        }
    }
    st.dark_mean_luma = dark_luma_sum / static_cast<double>(g_total);

    auto pct = [](std::vector<float> &v, double q) -> double {
        if (v.empty()) return 0.0;
        const size_t k = std::min(v.size() - 1u, static_cast<size_t>(q * static_cast<double>(v.size() - 1u)));
        std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(k), v.end());
        return static_cast<double>(v[k]);
    };

    st.mid_samples = mid_ratios.size();
    st.eff_ratio_mid_p10 = pct(mid_ratios, 0.10);
    st.eff_ratio_mid_p50 = pct(mid_ratios, 0.50);
    st.eff_ratio_mid_p90 = pct(mid_ratios, 0.90);

    st.hi_samples = hi_ratios.size();
    st.eff_ratio_hi_p10 = pct(hi_ratios, 0.10);
    st.eff_ratio_hi_p50 = pct(hi_ratios, 0.50);
    st.eff_ratio_hi_p90 = pct(hi_ratios, 0.90);

    st.nearwhite_samples = nw_ydark.size();
    st.y_dark_nearwhite_p50 = pct(nw_ydark, 0.50);
    st.y_dark_nearwhite_p90 = pct(nw_ydark, 0.90);
    return st;
}

}  // namespace fb
