#pragma once
// FilmBox Native — 4-core C++20 (ARM64 NEON-accelerated) in-place full-res film renderer.
// Fused single-pass per strip: sky colour fix + 3D LUT + single-pass 1/4 halation + VC4-matching grain.

#include "fb_geometry.hpp"
#include "fb_lut.hpp"

namespace fb {

struct FilmRenderStats {
    double glow_ms = 0.0;
    double render_ms = 0.0;
    double total_ms = 0.0;
    const char *engine = "cpu";
};

// Render WB shift + sky colour fix + 3D LUT + single-pass halation + grain IN-PLACE on `img`
// (zero extra 24 MB allocation; keeps 8 MP peak RSS well below 100 MB).
FilmRenderStats render_film_cpu(RgbImage &img,
                                const CubeLut &lut,
                                int colour_fix_preset,
                                bool halation = true,
                                float grain_strength = kDefaultGrainStrength,
                                int threads = 4,
                                int wb_shift_r = 0,
                                int wb_shift_b = 0);

}  // namespace fb
