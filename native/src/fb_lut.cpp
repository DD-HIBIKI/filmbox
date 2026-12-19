#include "fb_lut.hpp"
#include "fb_settings.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace fb {

namespace {

inline uint8_t clamp_u8(int v) noexcept {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Fast 1-channel horizontal + vertical box blur pass (O(1) per pixel sliding sum, multi-threaded).
void box_blur_1ch_pass(const uint8_t *src, uint8_t *tmp, uint8_t *dst, int w, int h, int radius, int threads) {
    if (radius <= 0 || w <= 1 || h <= 1) {
        if (dst != src) std::memcpy(dst, src, static_cast<size_t>(w) * h);
        return;
    }
    const int ksize = 2 * radius + 1;
    const int half = ksize / 2;
    const int nthreads = std::clamp(threads, 1, 4);

    auto run_parallel = [&](int total, auto &&fn) {
        if (nthreads <= 1 || total < 64) {
            fn(0, total);
            return;
        }
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads - 1));
        for (int t = 0; t < nthreads - 1; ++t) {
            int a = t * total / nthreads;
            int b = (t + 1) * total / nthreads;
            pool.emplace_back(fn, a, b);
        }
        fn((nthreads - 1) * total / nthreads, total);
        for (auto &th : pool) th.join();
    };

    // Horizontal pass: src -> tmp
    run_parallel(h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t *srow = src + static_cast<size_t>(y) * w;
            uint8_t *drow = tmp + static_cast<size_t>(y) * w;
            int acc = static_cast<int>(srow[0]) * (radius + 1);
            for (int dx = 1; dx <= radius; ++dx) {
                acc += srow[std::min(dx, w - 1)];
            }
            for (int x = 0; x < w; ++x) {
                drow[x] = static_cast<uint8_t>((acc + half) / ksize);
                int x_add = std::min(x + radius + 1, w - 1);
                int x_sub = std::max(x - radius, 0);
                acc += static_cast<int>(srow[x_add]) - static_cast<int>(srow[x_sub]);
            }
        }
    });

    // Vertical pass: tmp -> dst
    run_parallel(w, [&](int x0, int x1) {
        for (int x = x0; x < x1; ++x) {
            int acc = static_cast<int>(tmp[x]) * (radius + 1);
            for (int dy = 1; dy <= radius; ++dy) {
                acc += tmp[static_cast<size_t>(std::min(dy, h - 1)) * w + x];
            }
            for (int y = 0; y < h; ++y) {
                dst[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>((acc + half) / ksize);
                int y_add = std::min(y + radius + 1, h - 1);
                int y_sub = std::max(y - radius, 0);
                acc += static_cast<int>(tmp[static_cast<size_t>(y_add) * w + x]) -
                       static_cast<int>(tmp[static_cast<size_t>(y_sub) * w + x]);
            }
        }
    });
}

inline double vc4_hash(int x, int y) noexcept {
    double qx = static_cast<double>(x % kGrainPeriod);
    double qy = static_cast<double>(y % kGrainPeriod);
    double v = (qx * 17.31 + qy * 43.17) * (qx * 0.13 + qy * 0.07 + 1.13);
    return v - std::floor(v);
}

}  // namespace

float colour_fix_sky_lift(int preset_idx) noexcept {
    int idx = std::clamp(preset_idx, 0, static_cast<int>(kColourFixSkyLift.size()) - 1);
    return static_cast<float>(kColourFixSkyLift[static_cast<size_t>(idx)]);
}

int colour_fix_sky_q8(int preset_idx) noexcept {
    return static_cast<int>(std::lround(static_cast<double>(colour_fix_sky_lift(preset_idx)) * 256.0));
}

CubeLut load_cube_lut(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("cannot open LUT: " + path.string());
    }

    int size = 0;
    std::array<double, 3> dmin{0.0, 0.0, 0.0};
    std::array<double, 3> dmax{1.0, 1.0, 1.0};
    std::vector<float> vals;
    vals.reserve(33u * 33u * 33u * 3u);

    std::string line;
    while (std::getline(in, line)) {
        size_t p = 0;
        while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
        if (p >= line.size() || line[p] == '#') continue;

        char first = line[p];
        if (std::isalpha(static_cast<unsigned char>(first))) {
            std::string upper;
            upper.reserve(16);
            for (size_t i = p; i < line.size() && upper.size() < 16 && !std::isspace(static_cast<unsigned char>(line[i])); ++i) {
                upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(line[i]))));
            }
            if (upper == "LUT_3D_SIZE") {
                const char *rest = line.c_str() + p + 11;
                size = static_cast<int>(std::strtol(rest, nullptr, 10));
            } else if (upper == "LUT_1D_SIZE") {
                throw std::runtime_error("1D LUT not supported: " + path.string());
            } else if (upper == "DOMAIN_MIN") {
                std::sscanf(line.c_str() + p + 10, "%lf %lf %lf", &dmin[0], &dmin[1], &dmin[2]);
            } else if (upper == "DOMAIN_MAX") {
                std::sscanf(line.c_str() + p + 10, "%lf %lf %lf", &dmax[0], &dmax[1], &dmax[2]);
            }
            continue;
        }

        const char *cur = line.c_str() + p;
        char *end = nullptr;
        float r = std::strtof(cur, &end);
        if (end == cur) continue;
        cur = end;
        float g = std::strtof(cur, &end);
        if (end == cur) continue;
        cur = end;
        float b = std::strtof(cur, &end);
        if (end == cur) continue;
        vals.push_back(r);
        vals.push_back(g);
        vals.push_back(b);
    }

    if (size < 2 || size > 65 || vals.size() != static_cast<size_t>(size) * size * size * 3u) {
        throw std::runtime_error("invalid .cube LUT: " + path.string());
    }

    const bool need_norm = (dmin[0] != 0.0 || dmin[1] != 0.0 || dmin[2] != 0.0 ||
                            dmax[0] != 1.0 || dmax[1] != 1.0 || dmax[2] != 1.0);
    if (need_norm) {
        std::array<double, 3> span{
            (dmax[0] - dmin[0]) != 0.0 ? (dmax[0] - dmin[0]) : 1.0,
            (dmax[1] - dmin[1]) != 0.0 ? (dmax[1] - dmin[1]) : 1.0,
            (dmax[2] - dmin[2]) != 0.0 ? (dmax[2] - dmin[2]) : 1.0,
        };
        for (size_t i = 0; i < vals.size(); i += 3) {
            for (int c = 0; c < 3; ++c) {
                double n = (static_cast<double>(vals[i + c]) - dmin[c]) / span[c];
                vals[i + c] = static_cast<float>(std::clamp(n, 0.0, 1.0));
            }
        }
    }

    CubeLut lut;
    lut.size = size;
    lut.path = path.string();
    lut.is_monochrome = true;

    const size_t entries = static_cast<size_t>(size) * size * size;
    lut.table_rgbx.resize(entries * 4u);
    for (size_t i = 0; i < entries; ++i) {
        float rf = std::clamp(vals[i * 3 + 0], 0.0f, 1.0f);
        float gf = std::clamp(vals[i * 3 + 1], 0.0f, 1.0f);
        float bf = std::clamp(vals[i * 3 + 2], 0.0f, 1.0f);
        if (lut.is_monochrome && (std::abs(rf - gf) >= 1e-3f || std::abs(gf - bf) >= 1e-3f)) {
            lut.is_monochrome = false;
        }
        lut.table_rgbx[i * 4 + 0] = static_cast<uint8_t>(rf * 255.0f + 0.5f);
        lut.table_rgbx[i * 4 + 1] = static_cast<uint8_t>(gf * 255.0f + 0.5f);
        lut.table_rgbx[i * 4 + 2] = static_cast<uint8_t>(bf * 255.0f + 0.5f);
        lut.table_rgbx[i * 4 + 3] = 0;
    }

    // Record LUT white-point luminance from corner (N-1, N-1, N-1) so highlight glow threshold
    // adapts cleanly across film stocks that roll off highlights (e.g. Ektar=233, Classic Chrome=250).
    {
        const size_t wi = (entries - 1u) * 4u;
        const int wr = lut.table_rgbx[wi + 0];
        const int wg = lut.table_rgbx[wi + 1];
        const int wb = lut.table_rgbx[wi + 2];
        lut.white_luma = static_cast<uint8_t>((77 * wr + 150 * wg + 29 * wb + 128) >> 8);
    }

    // Build 2D GL atlas layout: width = N*N (x = b*N + r), height = N (y = g), RGB8.
    lut.atlas_rgb8.resize(entries * 3u);
    for (int g = 0; g < size; ++g) {
        for (int b = 0; b < size; ++b) {
            for (int r = 0; r < size; ++r) {
                const size_t src_i = (static_cast<size_t>(b) * size + g) * size + r;
                const size_t dst_x = static_cast<size_t>(b) * size + r;
                const size_t dst_i = static_cast<size_t>(g) * (static_cast<size_t>(size) * size) + dst_x;
                lut.atlas_rgb8[dst_i * 3 + 0] = lut.table_rgbx[src_i * 4 + 0];
                lut.atlas_rgb8[dst_i * 3 + 1] = lut.table_rgbx[src_i * 4 + 1];
                lut.atlas_rgb8[dst_i * 3 + 2] = lut.table_rgbx[src_i * 4 + 2];
            }
        }
    }

    // Precompute 0..255 trilinear index & Q8 fractional weight tables.
    const double scale = static_cast<double>(size - 1) / 255.0;
    for (int v = 0; v < 256; ++v) {
        double pos = static_cast<double>(v) * scale;
        int i0 = std::min(size - 1, static_cast<int>(std::floor(pos)));
        int i1 = std::min(size - 1, i0 + 1);
        int wq = std::clamp(static_cast<int>(std::lround((pos - i0) * 256.0)), 0, 256);
        lut.idx0[static_cast<size_t>(v)] = static_cast<uint8_t>(i0);
        lut.idx1[static_cast<size_t>(v)] = static_cast<uint8_t>(i1);
        lut.weight_q8[static_cast<size_t>(v)] = static_cast<uint16_t>(wq);
    }
    return lut;
}

std::shared_ptr<const CubeLut> get_cached_lut(const std::filesystem::path &path) {
    namespace fs = std::filesystem;
    struct CacheItem {
        std::string key;
        fs::file_time_type mtime{};
        std::shared_ptr<const CubeLut> lut;
    };
    static std::mutex mu;
    static std::vector<CacheItem> cache;

    std::error_code ec;
    fs::file_time_type mt = fs::last_write_time(path, ec);
    std::string key = path.string();

    {
        std::lock_guard<std::mutex> lock(mu);
        for (auto &item : cache) {
            if (item.key == key && item.mtime == mt) {
                return item.lut;
            }
        }
    }

    auto loaded = std::make_shared<CubeLut>(load_cube_lut(path));
    {
        std::lock_guard<std::mutex> lock(mu);
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (it->key == key) {
                cache.erase(it);
                break;
            }
        }
        if (cache.size() >= 2) {
            cache.erase(cache.begin());
        }
        cache.push_back({key, mt, loaded});
    }
    return loaded;
}

double apply_colour_fix_rgb(RgbImage &img, int colour_fix_preset, int threads, int wb_shift_r, int wb_shift_b) {
    using namespace std::chrono;
    const auto t0 = steady_clock::now();
    const int sky_q = colour_fix_sky_q8(colour_fix_preset);
    const bool use_wb = (wb_shift_r != 0 || wb_shift_b != 0);
    if ((sky_q <= 0 && !use_wb) || img.empty()) return 0.0;

    const auto r_lut = make_wb_shift_lut(wb_shift_r);
    const auto b_lut = make_wb_shift_lut(wb_shift_b);
    const int nthreads = std::clamp(threads, 1, 4);
    const uint32_t w = img.w;
    const uint32_t h = img.h;
    uint8_t *base = img.pixels.data();

    auto worker = [&](uint32_t y0, uint32_t y1) {
        const size_t n_px = static_cast<size_t>(y1 - y0) * w;
        uint8_t *p = base + static_cast<size_t>(y0) * w * 3u;
        for (size_t i = 0; i < n_px; ++i) {
            if (use_wb) {
                p[0] = r_lut[p[0]];
                p[2] = b_lut[p[2]];
            }
            if (sky_q > 0) {
                const uint8_t g = p[1];
                const uint8_t b = p[2];
                if (b > g) {
                    int ng = static_cast<int>(g) + ((static_cast<int>(b - g) * sky_q + 128) >> 8);
                    p[1] = static_cast<uint8_t>(ng > 255 ? 255 : ng);
                }
            }
            p += 3;
        }
    };

    if (nthreads <= 1 || h < 64) {
        worker(0, h);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads - 1));
        for (int t = 0; t < nthreads - 1; ++t) {
            uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * h / nthreads);
            uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * h / nthreads);
            pool.emplace_back(worker, y0, y1);
        }
        uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(nthreads - 1) * h / nthreads);
        worker(y0, h);
        for (auto &th : pool) th.join();
    }
    return duration<double, std::milli>(steady_clock::now() - t0).count();
}

void eval_lut_trilinear(const CubeLut &lut,
                        uint8_t r,
                        uint8_t g,
                        uint8_t b,
                        uint8_t &out_r,
                        uint8_t &out_g,
                        uint8_t &out_b) noexcept {
    const int n = lut.size;
    const int n2 = n * n;
    const uint8_t *tbl = lut.table_rgbx.data();

    const int r0 = lut.idx0[r], r1 = lut.idx1[r], wr = lut.weight_q8[r], ir = 256 - wr;
    const int g0 = lut.idx0[g], g1 = lut.idx1[g], wg = lut.weight_q8[g], ig = 256 - wg;
    const int b0 = lut.idx0[b], b1 = lut.idx1[b], wb = lut.weight_q8[b], ib = 256 - wb;

    const int ob0 = b0 * n2, ob1 = b1 * n2;
    const int og0 = g0 * n, og1 = g1 * n;

    const uint8_t *p000 = tbl + (ob0 + og0 + r0) * 4;
    const uint8_t *p100 = tbl + (ob0 + og0 + r1) * 4;
    const uint8_t *p010 = tbl + (ob0 + og1 + r0) * 4;
    const uint8_t *p110 = tbl + (ob0 + og1 + r1) * 4;
    const uint8_t *p001 = tbl + (ob1 + og0 + r0) * 4;
    const uint8_t *p101 = tbl + (ob1 + og0 + r1) * 4;
    const uint8_t *p011 = tbl + (ob1 + og1 + r0) * 4;
    const uint8_t *p111 = tbl + (ob1 + og1 + r1) * 4;

    uint8_t res[3];
    for (int c = 0; c < 3; ++c) {
        int c00 = (p000[c] * ir + p100[c] * wr) >> 8;
        int c10 = (p010[c] * ir + p110[c] * wr) >> 8;
        int c01 = (p001[c] * ir + p101[c] * wr) >> 8;
        int c11 = (p011[c] * ir + p111[c] * wr) >> 8;
        int c0 = (c00 * ig + c10 * wg) >> 8;
        int c1 = (c01 * ig + c11 * wg) >> 8;
        res[c] = clamp_u8((c0 * ib + c1 * wb + 128) >> 8);
    }
    out_r = res[0];
    out_g = res[1];
    out_b = res[2];
}

RgbImage build_glow_single_pass(const RgbImage &src,
                                const CubeLut &lut,
                                int colour_fix_preset,
                                int threshold,
                                float strength,
                                int threads,
                                int wb_shift_r,
                                int wb_shift_b) {
    RgbImage glow;
    if (src.empty() || !lut.valid()) return glow;

    const uint32_t w = src.w;
    const uint32_t h = src.h;
    const uint32_t sw = std::max<uint32_t>(1, w / 4u);
    const uint32_t sh = std::max<uint32_t>(1, h / 4u);
    const int sky_q = colour_fix_sky_q8(colour_fix_preset);
    const bool use_wb = (wb_shift_r != 0 || wb_shift_b != 0);
    const auto r_lut = make_wb_shift_lut(wb_shift_r);
    const auto b_lut = make_wb_shift_lut(wb_shift_b);
    const int white_l = std::clamp(static_cast<int>(lut.white_luma), 180, 255);
    const int auto_thresh = std::clamp(white_l - 26, 170, 232);
    const int eff_req = (threshold < 0) ? auto_thresh : std::min(threshold, auto_thresh);
    const int thresh = std::clamp(eff_req, 0, white_l - 1);
    const int span = std::max(1, white_l - thresh);

    // 1. Single-pass 4x4 box downsample + WB shift + sky fix + 3D LUT + smooth quadratic highlight mask.
    //    Quadratic ramp (t^2) keeps bright skin, white rice, and matte paper napkins crisp while
    //    allowing genuine specular/overexposed light sources to bloom naturally.
    std::vector<uint8_t> mask(static_cast<size_t>(sw) * sh, 0);
    const uint8_t *sbase = src.pixels.data();
    const size_t sstride = static_cast<size_t>(w) * 3u;

    auto down_worker = [&](uint32_t gy0, uint32_t gy1) {
        for (uint32_t gy = gy0; gy < gy1; ++gy) {
            const uint32_t sy0 = gy * 4u;
            const uint32_t sy_end = std::min(h, sy0 + 4u);
            uint8_t *mrow = mask.data() + static_cast<size_t>(gy) * sw;
            for (uint32_t gx = 0; gx < sw; ++gx) {
                const uint32_t sx0 = gx * 4u;
                const uint32_t sx_end = std::min(w, sx0 + 4u);
                uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                for (uint32_t sy = sy0; sy < sy_end; ++sy) {
                    const uint8_t *row = sbase + static_cast<size_t>(sy) * sstride + sx0 * 3u;
                    for (uint32_t sx = sx0; sx < sx_end; ++sx) {
                        sr += row[0];
                        sg += row[1];
                        sb += row[2];
                        row += 3;
                        ++cnt;
                    }
                }
                uint8_t r = static_cast<uint8_t>(cnt == 16 ? ((sr + 8) >> 4) : (sr / cnt));
                uint8_t g = static_cast<uint8_t>(cnt == 16 ? ((sg + 8) >> 4) : (sg / cnt));
                uint8_t b = static_cast<uint8_t>(cnt == 16 ? ((sb + 8) >> 4) : (sb / cnt));
                if (use_wb) {
                    r = r_lut[r];
                    b = b_lut[b];
                }
                g = sky_fix_green(g, b, sky_q);

                uint8_t lr, lg, lb;
                eval_lut_trilinear(lut, r, g, b, lr, lg, lb);
                int luma = (77 * lr + 150 * lg + 29 * lb + 128) >> 8;
                if (luma > thresh) {
                    const int t_q8 = std::min(256, ((luma - thresh) * 256 + span / 2) / span);
                    const int quad_m = (t_q8 * t_q8 * 255 + 32768) >> 16;  // t^2 in [0..255]
                    mrow[gx] = static_cast<uint8_t>(quad_m > 255 ? 255 : quad_m);
                }
            }
        }
    };

    const int nthreads = std::clamp(threads, 1, 4);
    if (nthreads <= 1 || sh < 32) {
        down_worker(0, sh);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads - 1));
        for (int t = 0; t < nthreads - 1; ++t) {
            uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * sh / nthreads);
            uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * sh / nthreads);
            pool.emplace_back(down_worker, y0, y1);
        }
        uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(nthreads - 1) * sh / nthreads);
        down_worker(y0, sh);
        for (auto &th : pool) th.join();
    }

    // 2a. Layer 1 — Tight red-orange film halation (3-pass box blur at 1/4 scale, sigma ~9.8px at 8MP).
    const int r_hal = std::max(1, static_cast<int>(std::lround(std::max(w, h) / 1600.0)));
    std::vector<uint8_t> tmp(mask.size());
    std::vector<uint8_t> hal(mask.size());
    std::vector<uint8_t> hal_tmp(mask.size());
    box_blur_1ch_pass(mask.data(), tmp.data(), hal.data(), static_cast<int>(sw), static_cast<int>(sh), r_hal, nthreads);
    box_blur_1ch_pass(hal.data(), tmp.data(), hal_tmp.data(), static_cast<int>(sw), static_cast<int>(sh), r_hal, nthreads);
    box_blur_1ch_pass(hal_tmp.data(), tmp.data(), hal.data(), static_cast<int>(sw), static_cast<int>(sh), r_hal, nthreads);

    // 2b. Layer 2 — Soft wide atmospheric bloom (1/8-scale 3-pass box blur, sigma ~48px at 8MP, <1.5 ms).
    std::vector<uint8_t> bloom(mask.size());
    if (sw >= 16u && sh >= 16u) {
        const uint32_t bw = sw / 2u;
        const uint32_t bh = sh / 2u;
        std::vector<uint8_t> m8(static_cast<size_t>(bw) * bh);
        for (uint32_t y = 0; y < bh; ++y) {
            const uint8_t *r0 = mask.data() + static_cast<size_t>(y * 2u) * sw;
            const uint8_t *r1 = r0 + sw;
            uint8_t *dst = m8.data() + static_cast<size_t>(y) * bw;
            for (uint32_t x = 0; x < bw; ++x) {
                const uint32_t sx = x * 2u;
                dst[x] = static_cast<uint8_t>((static_cast<uint32_t>(r0[sx]) + r0[sx + 1u] +
                                               r1[sx] + r1[sx + 1u] + 2u) >> 2);
            }
        }
        const int r_bloom = std::max(2, static_cast<int>(std::lround(std::max(w, h) / 640.0)));
        std::vector<uint8_t> btmp(m8.size()), b1(m8.size()), b2(m8.size());
        box_blur_1ch_pass(m8.data(), btmp.data(), b1.data(), static_cast<int>(bw), static_cast<int>(bh), r_bloom, nthreads);
        box_blur_1ch_pass(b1.data(), btmp.data(), b2.data(), static_cast<int>(bw), static_cast<int>(bh), r_bloom, nthreads);
        box_blur_1ch_pass(b2.data(), btmp.data(), b1.data(), static_cast<int>(bw), static_cast<int>(bh), r_bloom, nthreads);

        // Bilinear upsample 1/8 -> 1/4
        for (uint32_t y = 0; y < sh; ++y) {
            const double fy = (static_cast<double>(y) + 0.5) * (static_cast<double>(bh) / static_cast<double>(sh)) - 0.5;
            const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, static_cast<int>(bh) - 1);
            const int y1 = std::min(y0 + 1, static_cast<int>(bh) - 1);
            const int wy = std::clamp(static_cast<int>(std::lround((fy - y0) * 256.0)), 0, 256);
            const int iwy = 256 - wy;
            const uint8_t *br0 = b1.data() + static_cast<size_t>(y0) * bw;
            const uint8_t *br1 = b1.data() + static_cast<size_t>(y1) * bw;
            uint8_t *drow = bloom.data() + static_cast<size_t>(y) * sw;
            for (uint32_t x = 0; x < sw; ++x) {
                const double fx = (static_cast<double>(x) + 0.5) * (static_cast<double>(bw) / static_cast<double>(sw)) - 0.5;
                const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, static_cast<int>(bw) - 1);
                const int x1 = std::min(x0 + 1, static_cast<int>(bw) - 1);
                const int wx = std::clamp(static_cast<int>(std::lround((fx - x0) * 256.0)), 0, 256);
                const int iwx = 256 - wx;
                const int top = (br0[x0] * iwx + br0[x1] * wx) >> 8;
                const int bot = (br1[x0] * iwx + br1[x1] * wx) >> 8;
                drow[x] = static_cast<uint8_t>((top * iwy + bot * wy + 128) >> 8);
            }
        }
    } else {
        bloom = hal;
    }

    // 3. Combine Layer 1 (tight brick-red halation) + Layer 2 (gentle wide bloom) into single RGB glow texture.
    // AGENTS.md §4: Monochrome LUTs strictly get neutral silver glow (v, v, v);
    // color LUTs get distinct brick/vermilion halation (1.0, 0.28, 0.09) + subtle warm bloom (1.0, 0.90, 0.78).
    glow.w = sw;
    glow.h = sh;
    glow.pixels.resize(static_cast<size_t>(sw) * sh * 3u);
    const float str = std::clamp(strength, 0.0f, 2.0f);
    const size_t total = static_cast<size_t>(sw) * sh;
    uint8_t *out = glow.pixels.data();

    if (lut.is_monochrome) {
        const float w_hal = str * 0.65f;
        const float w_blm = str * 0.41f;
        for (size_t i = 0; i < total; ++i) {
            const float v = static_cast<float>(hal[i]) * w_hal + static_cast<float>(bloom[i]) * w_blm;
            const uint8_t q = clamp_u8(static_cast<int>(v + 0.5f));
            out[i * 3 + 0] = q;
            out[i * 3 + 1] = q;
            out[i * 3 + 2] = q;
        }
    } else {
        const float w_hal = str;          // default 0.34
        const float w_blm = str * 0.40f;  // default ~0.136
        for (size_t i = 0; i < total; ++i) {
            // Core protection: full crisp red-orange halation bleeding onto dark/mid edges,
            // tapered by 55% inside already-clipped white interiors to prevent R-only clipping rings.
            const float edge_wt = 1.0f - 0.55f * (static_cast<float>(mask[i]) * (1.0f / 255.0f));
            const float hs = static_cast<float>(hal[i]) * edge_wt * w_hal;
            const float bs = static_cast<float>(bloom[i]) * w_blm;
            out[i * 3 + 0] = clamp_u8(static_cast<int>(hs * 1.00f + bs * 1.00f + 0.5f));
            out[i * 3 + 1] = clamp_u8(static_cast<int>(hs * 0.28f + bs * 0.90f + 0.5f));
            out[i * 3 + 2] = clamp_u8(static_cast<int>(hs * 0.09f + bs * 0.78f + 0.5f));
        }
    }
    return glow;
}

const std::array<int8_t, kGrainPeriod * kGrainPeriod> &grain_noise_table() noexcept {
    static const std::array<int8_t, kGrainPeriod * kGrainPeriod> table = [] {
        // 1. Generate periodic 251x251 triangular zero-mean monochrome noise
        std::array<double, kGrainPeriod * kGrainPeriod> raw{};
        for (int y = 0; y < kGrainPeriod; ++y) {
            for (int x = 0; x < kGrainPeriod; ++x) {
                const double h1 = vc4_hash(x, y);
                const double h2 = vc4_hash(x + 17, y + 31);
                raw[static_cast<size_t>(y) * kGrainPeriod + x] = (h1 + h2) - 1.0;  // [-1.0, +1.0]
            }
        }
        // 2. Apply periodic 3x3 Gaussian clump filter ([1 2 1; 2 4 2; 1 2 1] / 16, sigma ~0.71px -> ~1.35x clump)
        //    and restore RMS variance (x1.95) for authentic silver-halide grain texture at zero runtime cost.
        std::array<int8_t, kGrainPeriod * kGrainPeriod> t{};
        for (int y = 0; y < kGrainPeriod; ++y) {
            const int ym = (y + kGrainPeriod - 1) % kGrainPeriod;
            const int yp = (y + 1) % kGrainPeriod;
            for (int x = 0; x < kGrainPeriod; ++x) {
                const int xm = (x + kGrainPeriod - 1) % kGrainPeriod;
                const int xp = (x + 1) % kGrainPeriod;
                const double s =
                    1.0 * raw[static_cast<size_t>(ym) * kGrainPeriod + xm] +
                    2.0 * raw[static_cast<size_t>(ym) * kGrainPeriod + x] +
                    1.0 * raw[static_cast<size_t>(ym) * kGrainPeriod + xp] +
                    2.0 * raw[static_cast<size_t>(y) * kGrainPeriod + xm] +
                    4.0 * raw[static_cast<size_t>(y) * kGrainPeriod + x] +
                    2.0 * raw[static_cast<size_t>(y) * kGrainPeriod + xp] +
                    1.0 * raw[static_cast<size_t>(yp) * kGrainPeriod + xm] +
                    2.0 * raw[static_cast<size_t>(yp) * kGrainPeriod + x] +
                    1.0 * raw[static_cast<size_t>(yp) * kGrainPeriod + xp];
                const double clumped = (s / 16.0) * 1.95;
                const int q = std::clamp(static_cast<int>(std::lround(clumped * 127.0)), -127, 127);
                t[static_cast<size_t>(y) * kGrainPeriod + x] = static_cast<int8_t>(q);
            }
        }
        return t;
    }();
    return table;
}

void grade_preview_rgb(const uint8_t *src,
                       uint32_t w,
                       uint32_t h,
                       bool src_bgr,
                       const CubeLut *lut,
                       int colour_fix_preset,
                       std::vector<uint8_t> &dst_rgb,
                       int wb_shift_r,
                       int wb_shift_b) {
    const size_t n = static_cast<size_t>(w) * h;
    dst_rgb.resize(n * 3u);
    const int sky_q = colour_fix_sky_q8(colour_fix_preset);
    const bool use_wb = (wb_shift_r != 0 || wb_shift_b != 0);
    const auto r_lut = make_wb_shift_lut(wb_shift_r);
    const auto b_lut = make_wb_shift_lut(wb_shift_b);
    const bool use_lut = (lut != nullptr && lut->valid());

    for (size_t i = 0; i < n; ++i) {
        const uint8_t *sp = src + i * 3u;
        uint8_t r = src_bgr ? sp[2] : sp[0];
        uint8_t g = sp[1];
        uint8_t b = src_bgr ? sp[0] : sp[2];
        if (use_wb) {
            r = r_lut[r];
            b = b_lut[b];
        }
        g = sky_fix_green(g, b, sky_q);
        uint8_t *dp = dst_rgb.data() + i * 3u;
        if (use_lut) {
            eval_lut_trilinear(*lut, r, g, b, dp[0], dp[1], dp[2]);
        } else {
            dp[0] = r;
            dp[1] = g;
            dp[2] = b;
        }
    }
}

}  // namespace fb
