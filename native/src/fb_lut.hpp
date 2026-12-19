#pragma once
// FilmBox Native — .cube 3D LUT parser/cache, sky-only colour fix,
// single-pass 1/4-scale halation glow, and VC4-matching deterministic grain table.

#include "fb_geometry.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace fb {

inline constexpr int kGlowThreshold = 224;
inline constexpr float kGlowStrength = 0.34f;
inline constexpr float kDefaultGrainStrength = 5.0f;

struct CubeLut {
    int size = 0;                          // N (typically 13 or 33)
    bool is_monochrome = false;            // true for B&W stocks (neutral silver bloom, no warm halation)
    uint8_t white_luma = 255;              // luminance of LUT white corner (N-1,N-1,N-1) for relative glow threshold
    std::string path;
    std::vector<uint8_t> table_rgbx;       // N^3 * 4 bytes (R fastest, then G, then B; padded [R,G,B,0])
    std::vector<uint8_t> atlas_rgb8;       // (N*N) * N * 3 bytes (row y=G, col x=B*N+R) for GLES2

    // Precomputed 0..255 -> (idx0, idx1, Q8 weight 0..256) for branchless trilinear lookup.
    std::array<uint8_t, 256> idx0{};
    std::array<uint8_t, 256> idx1{};
    std::array<uint16_t, 256> weight_q8{};

    bool valid() const noexcept { return size >= 2 && !table_rgbx.empty(); }
};

// Parse a .cube 3D LUT file (supports DOMAIN_MIN / DOMAIN_MAX and 13^3 / 33^3 / arbitrary N^3).
CubeLut load_cube_lut(const std::filesystem::path &path);

// Small thread-safe LRU cache (cap=2, keyed by path + mtime) matching filmbox.py.
std::shared_ptr<const CubeLut> get_cached_lut(const std::filesystem::path &path);

// Sky-only colour fix (AGENTS.md §4): lifts G toward B only where B > G.
// Neutral walls, skin tones, and foliage (B <= G) are 0/255 untouched.
inline uint8_t sky_fix_green(uint8_t g, uint8_t b, int sky_q8) noexcept {
    if (sky_q8 <= 0 || b <= g) return g;
    int ng = static_cast<int>(g) + ((static_cast<int>(b - g) * sky_q8 + 128) >> 8);
    return static_cast<uint8_t>(ng > 255 ? 255 : ng);
}

// Convert colour_fix preset index (0..3) to Q8 sky_lift (0..256) and float sky_lift (0..1).
float colour_fix_sky_lift(int preset_idx) noexcept;
int colour_fix_sky_q8(int preset_idx) noexcept;

// Fujifilm WB Shift gain (shift in -4..+4, ~4.5% per step; 0 -> exact 1.0f no-op).
inline float wb_shift_gain(int shift) noexcept {
    if (shift == 0) return 1.0f;
    const int s = (shift < -4) ? -4 : (shift > 4 ? 4 : shift);
    return 1.0f + static_cast<float>(s) * 0.045f;
}

// Precompute 256-byte channel LUT for fast zero-branch WB Shift on CPU/preview.
inline std::array<uint8_t, 256> make_wb_shift_lut(int shift) noexcept {
    std::array<uint8_t, 256> tbl{};
    const float g = wb_shift_gain(shift);
    for (int i = 0; i < 256; ++i) {
        int v = static_cast<int>(static_cast<float>(i) * g + 0.5f);
        tbl[static_cast<size_t>(i)] = static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    return tbl;
}

// Multi-threaded in-place WB shift + sky-only colour fix on an RGB888 image (used by NORMAL mode).
// Returns elapsed milliseconds.
double apply_colour_fix_rgb(RgbImage &img,
                            int colour_fix_preset,
                            int threads = 4,
                            int wb_shift_r = 0,
                            int wb_shift_b = 0);

// Single-pixel trilinear 3D LUT evaluation (exact match to GLES2 2D-atlas trilinear).
void eval_lut_trilinear(const CubeLut &lut,
                        uint8_t r,
                        uint8_t g,
                        uint8_t b,
                        uint8_t &out_r,
                        uint8_t &out_g,
                        uint8_t &out_b) noexcept;

// Single-pass 1/4-scale two-layer film glow:
// Downsamples 4x4 -> applies WB shift + sky colour fix + 3D LUT -> relative-to-white_luma quadratic mask
// -> Layer 1 tight brick-red halation (1.0, 0.28, 0.09) with core protection + Layer 2 soft 1/8-scale warm bloom (1.0, 0.90, 0.78).
// Monochrome LUTs strictly get neutral silver glow (v, v, v); LUT is always applied BEFORE glow (AGENTS.md §4).
RgbImage build_glow_single_pass(const RgbImage &src,
                                const CubeLut &lut,
                                int colour_fix_preset,
                                int threshold = kGlowThreshold,
                                float strength = kGlowStrength,
                                int threads = 4,
                                int wb_shift_r = 0,
                                int wb_shift_b = 0);

// Precomputed 251x251 periodic triangular grain noise table matching the VC4 FP16-safe GLSL hash
// `mod(floor(p), 251.0)` so CPU and GPU produce identical grain texture at every pixel.
// Values are Q7 signed [-128, +127] representing [-1.0, +1.0].
inline constexpr int kGrainPeriod = 251;
const std::array<int8_t, kGrainPeriod * kGrainPeriod> &grain_noise_table() noexcept;

// Fast live-preview grading (226x170 / 320x170 RGB/BGR -> RGB in <2 ms): WB shift + sky fix + 3D LUT.
void grade_preview_rgb(const uint8_t *src,
                       uint32_t w,
                       uint32_t h,
                       bool src_bgr,
                       const CubeLut *lut,
                       int colour_fix_preset,
                       std::vector<uint8_t> &dst_rgb,
                       int wb_shift_r = 0,
                       int wb_shift_b = 0);

}  // namespace fb
