#pragma once
// FilmBox Native — VC4 OpenGL ES 2.0 / EGL GPU film renderer.
// Supports zero-copy linear GBM EGLImage FBO ping-pong (bypassing glReadPixels T-tile untiling),
// GL_NV_pixel_buffer_object async readback, and sync glReadPixels fallback.
// Strictly obeys all 6 AGENTS.md §2 VideoCore IV rules:
//   1. GL_RGB (0x1907) vs GL_RGBA (0x1908) distinct; GL_UNPACK_ALIGNMENT = 1 before RGB upload.
//   2. EGL context created and bound ONLY on the process main thread (never worker threads).
//   3. Separate src_tex_ and dst_tex_ (no GLES2 FBO feedback loop).
//   4. Dimension change -> glDeleteTextures + glGenTextures; same size -> glTexSubImage2D.
//   5. Never cache glow by raw pointer address (ABA safe).
//   6. 1:1 glViewport(0,0,cols,rows), grain normalized /255, mod(floor(p), 251.0) VC4-safe hash.

#include "fb_film_cpu.hpp"
#include "fb_geometry.hpp"
#include "fb_lut.hpp"

#include <memory>
#include <string>

namespace fb {

enum class GpuReadMode {
    Auto = 0,       // Prefer linear GBM EGLImage ping-pong -> PBO -> sync glReadPixels
    EglImage = 1,   // Linear GBM DMA-BUF EGLImage FBO (zero glReadPixels)
    Pbo = 2,        // GL_NV_pixel_buffer_object async ping-pong
    Sync = 3,       // Direct glReadPixels into cached RAM
};

struct GpuFilmOptions {
    int tile_size = 512;              // 512 (low CMA) or 1024 (fewer tiles); clamped to GL_MAX_TEXTURE_SIZE
    GpuReadMode read_mode = GpuReadMode::Auto;
    bool prefer_bgra_read = false;    // For PBO/Sync modes
    bool upload_rgba = true;          // NEON RGB->RGBA upload (faster on VC4 than GL_RGB)
    bool zero_copy_src = false;       // Linear GBM EGLImage source texture (bypass glTexSubImage2D)
};

struct GpuRenderStats {
    double glow_ms = 0.0;
    double upload_ms = 0.0;
    double draw_ms = 0.0;
    double readback_ms = 0.0;
    double total_ms = 0.0;
    const char *read_backend = "sync";
    bool zero_copy_src = false;
    int tile_size = 0;
    int tiles = 0;
};

class GpuFilmRenderer {
public:
    GpuFilmRenderer();
    ~GpuFilmRenderer();

    GpuFilmRenderer(const GpuFilmRenderer &) = delete;
    GpuFilmRenderer &operator=(const GpuFilmRenderer &) = delete;

    // Must be called on the process main thread (AGENTS.md §2.2).
    // Returns false and sets `err_out` if EGL/VC4 is unavailable.
    bool init(const GpuFilmOptions &opts, std::string *err_out = nullptr);

    bool ready() const noexcept;
    std::string renderer_name() const;
    int max_texture_size() const noexcept;
    const char *active_read_backend() const noexcept;

    // Render WB shift + sky colour fix + 3D LUT + single-pass halation + grain IN-PLACE on `img`.
    // Must be called on the same thread that called init() (process main thread).
    GpuRenderStats render(RgbImage &img,
                          const CubeLut &lut,
                          int colour_fix_preset,
                          bool halation = true,
                          float grain_strength = kDefaultGrainStrength,
                          int wb_shift_r = 0,
                          int wb_shift_b = 0);

    void shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fb
