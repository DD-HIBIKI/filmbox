#include "fb_film_cpu.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define FB_HAS_NEON 1
#else
#define FB_HAS_NEON 0
#endif

namespace fb {

namespace {

inline uint8_t clamp_u8(int v) noexcept {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Exact screen blend in [0..255]: c + g - round(c * g / 255).
// Avoids the `>> 8` off-by-one bug where c=255 and g>=129 computed 256 and wrapped uint8_t to 0 (cyan highlights!).
inline uint8_t screen_blend_u8(uint8_t c, int g) noexcept {
    const int prod = static_cast<int>(c) * g;
    const int div255 = (prod + 128 + ((prod + 128) >> 8)) >> 8;
    return clamp_u8(static_cast<int>(c) + g - div255);
}

#if FB_HAS_NEON
inline uint16x4_t load_rgbx_u16(const uint8_t *p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    uint8x8_t u8 = vreinterpret_u8_u32(vdup_n_u32(v));
    return vget_low_u16(vmovl_u8(u8));
}

inline void eval_lut_fast(const CubeLut &lut,
                          uint8_t r,
                          uint8_t g,
                          uint8_t b,
                          uint8_t &out_r,
                          uint8_t &out_g,
                          uint8_t &out_b) noexcept {
    const int n = lut.size;
    const int n2 = n * n;
    const uint8_t *tbl = lut.table_rgbx.data();

    const int r0 = lut.idx0[r], r1 = lut.idx1[r];
    const uint16_t wr = lut.weight_q8[r], ir = static_cast<uint16_t>(256 - wr);
    const int g0 = lut.idx0[g], g1 = lut.idx1[g];
    const uint16_t wg = lut.weight_q8[g], ig = static_cast<uint16_t>(256 - wg);
    const int b0 = lut.idx0[b], b1 = lut.idx1[b];
    const uint16_t wb = lut.weight_q8[b], ib = static_cast<uint16_t>(256 - wb);

    const int ob0 = b0 * n2, ob1 = b1 * n2;
    const int og0 = g0 * n, og1 = g1 * n;

    uint16x4_t c00 = vshr_n_u16(vmla_n_u16(vmul_n_u16(load_rgbx_u16(tbl + (ob0 + og0 + r0) * 4), ir),
                                           load_rgbx_u16(tbl + (ob0 + og0 + r1) * 4), wr), 8);
    uint16x4_t c10 = vshr_n_u16(vmla_n_u16(vmul_n_u16(load_rgbx_u16(tbl + (ob0 + og1 + r0) * 4), ir),
                                           load_rgbx_u16(tbl + (ob0 + og1 + r1) * 4), wr), 8);
    uint16x4_t c01 = vshr_n_u16(vmla_n_u16(vmul_n_u16(load_rgbx_u16(tbl + (ob1 + og0 + r0) * 4), ir),
                                           load_rgbx_u16(tbl + (ob1 + og0 + r1) * 4), wr), 8);
    uint16x4_t c11 = vshr_n_u16(vmla_n_u16(vmul_n_u16(load_rgbx_u16(tbl + (ob1 + og1 + r0) * 4), ir),
                                           load_rgbx_u16(tbl + (ob1 + og1 + r1) * 4), wr), 8);

    uint16x4_t c0 = vshr_n_u16(vmla_n_u16(vmul_n_u16(c00, ig), c10, wg), 8);
    uint16x4_t c1 = vshr_n_u16(vmla_n_u16(vmul_n_u16(c01, ig), c11, wg), 8);
    uint16x4_t fin = vmla_n_u16(vmul_n_u16(c0, ib), c1, wb);
    uint8x8_t res = vqrshrn_n_u16(vcombine_u16(fin, vdup_n_u16(0)), 8);

    out_r = vget_lane_u8(res, 0);
    out_g = vget_lane_u8(res, 1);
    out_b = vget_lane_u8(res, 2);
}
#else
inline void eval_lut_fast(const CubeLut &lut,
                          uint8_t r,
                          uint8_t g,
                          uint8_t b,
                          uint8_t &out_r,
                          uint8_t &out_g,
                          uint8_t &out_b) noexcept {
    eval_lut_trilinear(lut, r, g, b, out_r, out_g, out_b);
}
#endif

}  // namespace

FilmRenderStats render_film_cpu(RgbImage &img,
                                const CubeLut &lut,
                                int colour_fix_preset,
                                bool halation,
                                float grain_strength,
                                int threads,
                                int wb_shift_r,
                                int wb_shift_b) {
    using namespace std::chrono;
    FilmRenderStats stats;
    stats.engine = "cpu";
    if (img.empty() || !lut.valid()) return stats;

    const auto t0 = steady_clock::now();
    const int nthreads = std::clamp(threads, 1, 4);

    // 1. Single-pass 1/4-scale highlight glow (WB shift + sky fix + LUT applied inside glow pass).
    RgbImage glow;
    if (halation) {
        glow = build_glow_single_pass(img, lut, colour_fix_preset, kGlowThreshold, kGlowStrength, nthreads,
                                      wb_shift_r, wb_shift_b);
    }
    const auto t1 = steady_clock::now();
    stats.glow_ms = duration<double, std::milli>(t1 - t0).count();

    const uint32_t w = img.w;
    const uint32_t h = img.h;
    const int sky_q = colour_fix_sky_q8(colour_fix_preset);
    const bool use_wb = (wb_shift_r != 0 || wb_shift_b != 0);
    const auto r_lut = make_wb_shift_lut(wb_shift_r);
    const auto b_lut = make_wb_shift_lut(wb_shift_b);
    const bool use_glow = halation && !glow.empty();
    const bool use_grain = grain_strength > 0.0f;

    // Precompute bell-shaped luma -> grain amplitude scale (matches GPU FS):
    // organic silver-halide grain peaks in midtones/upper-shadows while rolling off cleanly in dead blacks & pure whites.
    std::array<int, 256> grain_scale_q8{};
    if (use_grain) {
        const double amp_grey = static_cast<double>(grain_strength) * 1.2;
        for (int l = 0; l < 256; ++l) {
            const double ln = static_cast<double>(l) / 255.0;
            const double tt = std::clamp(ln / 0.18, 0.0, 1.0);
            const double toe = 0.18 + 0.82 * (tt * tt * (3.0 - 2.0 * tt));
            const double hi = std::clamp(1.35 - ln * 1.45, 0.10, 1.0);
            const double wt = toe * hi;
            // Multiply by 256 / 127 so (noise_q7 * scale_q8 + 128) >> 8 gives exact grey delta
            grain_scale_q8[static_cast<size_t>(l)] =
                static_cast<int>(std::lround(wt * amp_grey * 256.0 / 127.0));
        }
    }
    const auto &grain_tbl = grain_noise_table();

    // Precompute horizontal bilinear glow coordinates (once per frame, ~16 KB in L1)
    std::vector<uint32_t> gx0, gx1;
    std::vector<uint16_t> gwx;
    const uint32_t gw = use_glow ? glow.w : 1u;
    const uint32_t gh = use_glow ? glow.h : 1u;
    if (use_glow) {
        gx0.resize(w);
        gx1.resize(w);
        gwx.resize(w);
        const double sx = static_cast<double>(gw) / static_cast<double>(w);
        for (uint32_t x = 0; x < w; ++x) {
            double fx = (static_cast<double>(x) + 0.5) * sx - 0.5;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, static_cast<int>(gw) - 1);
            int x1 = std::min(x0 + 1, static_cast<int>(gw) - 1);
            int wx = std::clamp(static_cast<int>(std::lround((fx - x0) * 256.0)), 0, 256);
            gx0[x] = static_cast<uint32_t>(x0) * 3u;
            gx1[x] = static_cast<uint32_t>(x1) * 3u;
            gwx[x] = static_cast<uint16_t>(wx);
        }
    }

    uint8_t *base = img.pixels.data();
    const uint8_t *gbase = use_glow ? glow.pixels.data() : nullptr;
    const double sy = static_cast<double>(gh) / static_cast<double>(h);

    auto strip_worker = [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            uint8_t *row = base + static_cast<size_t>(y) * w * 3u;
            const int8_t *grain_row = grain_tbl.data() + static_cast<size_t>(y % kGrainPeriod) * kGrainPeriod;

            const uint8_t *grow0 = nullptr;
            const uint8_t *grow1 = nullptr;
            int wy = 0, iwy = 256;
            if (use_glow) {
                double fy = (static_cast<double>(y) + 0.5) * sy - 0.5;
                int gy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, static_cast<int>(gh) - 1);
                int gy1 = std::min(gy0 + 1, static_cast<int>(gh) - 1);
                wy = std::clamp(static_cast<int>(std::lround((fy - gy0) * 256.0)), 0, 256);
                iwy = 256 - wy;
                grow0 = gbase + static_cast<size_t>(gy0) * gw * 3u;
                grow1 = gbase + static_cast<size_t>(gy1) * gw * 3u;
            }

            uint32_t x_mod = 0;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t r = use_wb ? r_lut[row[0]] : row[0];
                uint8_t b = use_wb ? b_lut[row[2]] : row[2];
                uint8_t g = sky_fix_green(row[1], b, sky_q);

                uint8_t cr, cg, cb;
                eval_lut_fast(lut, r, g, b, cr, cg, cb);

                if (use_glow) {
                    const uint32_t o0 = gx0[x];
                    const uint32_t o1 = gx1[x];
                    const int wx = gwx[x];
                    const int iwx = 256 - wx;

                    auto sample_g = [&](int c) -> int {
                        int top = (grow0[o0 + c] * iwx + grow0[o1 + c] * wx) >> 8;
                        int bot = (grow1[o0 + c] * iwx + grow1[o1 + c] * wx) >> 8;
                        return (top * iwy + bot * wy + 128) >> 8;
                    };
                    const int gr = sample_g(0);
                    const int gg = sample_g(1);
                    const int gb = sample_g(2);
                    // Exact screen blend: 1 - (1-c)*(1-g) = c + g - round(c*g/255)
                    cr = screen_blend_u8(cr, gr);
                    cg = screen_blend_u8(cg, gg);
                    cb = screen_blend_u8(cb, gb);
                }

                if (use_grain) {
                    const int luma = (77 * cr + 150 * cg + 29 * cb + 128) >> 8;
                    const int n = grain_row[x_mod];
                    const int delta = (n * grain_scale_q8[static_cast<size_t>(luma)] + 128) >> 8;
                    cr = clamp_u8(static_cast<int>(cr) + delta);
                    cg = clamp_u8(static_cast<int>(cg) + delta);
                    cb = clamp_u8(static_cast<int>(cb) + delta);
                }

                row[0] = cr;
                row[1] = cg;
                row[2] = cb;
                row += 3;
                if (++x_mod == kGrainPeriod) x_mod = 0;
            }
        }
    };

    if (nthreads <= 1 || h < 64) {
        strip_worker(0, h);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads - 1));
        for (int t = 0; t < nthreads - 1; ++t) {
            uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * h / nthreads);
            uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * h / nthreads);
            pool.emplace_back(strip_worker, y0, y1);
        }
        uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(nthreads - 1) * h / nthreads);
        strip_worker(y0, h);
        for (auto &th : pool) th.join();
    }

    const auto t2 = steady_clock::now();
    stats.render_ms = duration<double, std::milli>(t2 - t1).count();
    stats.total_ms = duration<double, std::milli>(t2 - t0).count();
    return stats;
}

}  // namespace fb
