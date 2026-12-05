#pragma once
// FilmBox Native — unified render=auto|gpu|cpu film rendering facade.
// Policy (docs/reports/2026-12-04-cpp-port-plan.md §4):
//   - On Cardputer Zero (Cortex-A53x4 + VC4 V3D 2.1):
//       4-core NEON CPU = 514-557 ms, ~45 MB RSS (zero Mesa/LLVM load)
//       VC4 EGLImage GPU = 692-706 ms (beats 900 ms target, +~70 MB Mesa RSS)
//   - Therefore render="auto" defaults to "cpu", while render="gpu" initializes
//     VC4 linear GBM EGLImage (falling back to PBO -> Sync -> CPU) lazily on the main thread.

#include "fb_film_cpu.hpp"
#include "fb_film_gpu.hpp"
#include "fb_geometry.hpp"
#include "fb_log.hpp"
#include "fb_lut.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace fb {

struct UnifiedRenderResult {
    std::string engine = "cpu";        // "cpu" or "gpu(eglimage)" / "gpu(pbo)" / "gpu(sync)"
    double lut_load_ms = 0.0;
    double glow_ms = 0.0;
    double render_ms = 0.0;
    double total_ms = 0.0;
    bool is_monochrome = false;
    bool fell_back_to_cpu = false;
};

class FilmRenderer {
public:
    FilmRenderer() = default;
    ~FilmRenderer() { shutdown(); }

    FilmRenderer(const FilmRenderer &) = delete;
    FilmRenderer &operator=(const FilmRenderer &) = delete;

    // Must be called on process main thread (AGENTS.md §2.2).
    UnifiedRenderResult render_lut(RgbImage &img,
                                   const std::filesystem::path &cube_path,
                                   int colour_fix_preset,
                                   std::string_view render_mode,
                                   bool halation = true,
                                   float grain_strength = kDefaultGrainStrength,
                                   int wb_shift_r = 0,
                                   int wb_shift_b = 0) {
        using namespace std::chrono;
        UnifiedRenderResult res;
        const auto t_all = steady_clock::now();

        const auto t_lut = steady_clock::now();
        auto lut = get_cached_lut(cube_path);
        res.lut_load_ms = duration<double, std::milli>(steady_clock::now() - t_lut).count();
        res.is_monochrome = lut->is_monochrome;

        const bool want_gpu = (render_mode == "gpu");
        if (want_gpu) {
            if (!gpu_attempted_) {
                gpu_attempted_ = true;
                auto g = std::make_unique<GpuFilmRenderer>();
                GpuFilmOptions opts;
                opts.tile_size = 512;
                opts.read_mode = GpuReadMode::Auto;  // Linear GBM EGLImage -> PBO -> Sync
                opts.upload_rgba = true;
                opts.zero_copy_src = true;
                std::string err;
                if (g->init(opts, &err)) {
                    log_event("GPU", "init ok renderer=" + g->renderer_name() +
                                         " backend=" + g->active_read_backend() +
                                         " maxt=" + std::to_string(g->max_texture_size()) +
                                         " " + proc_mem_str() + " | " + mem_snapshot());
                    gpu_ = std::move(g);
                } else {
                    log_event("GPU", "init failed (" + err + "), falling back to cpu");
                }
            }
            if (gpu_ && gpu_->ready()) {
                try {
                    auto gst = gpu_->render(img, *lut, colour_fix_preset, halation, grain_strength,
                                            wb_shift_r, wb_shift_b);
                    res.engine = std::string("gpu(") + gst.read_backend + ")";
                    res.glow_ms = gst.glow_ms;
                    res.render_ms = gst.total_ms - gst.glow_ms;
                    res.total_ms = duration<double, std::milli>(steady_clock::now() - t_all).count();
                    return res;
                } catch (const std::exception &e) {
                    log_event("GPU", std::string("render failed (") + e.what() + "), falling back to cpu");
                    gpu_->shutdown();
                    gpu_.reset();
                    res.fell_back_to_cpu = true;
                }
            } else {
                res.fell_back_to_cpu = true;
            }
        }

        auto cst = render_film_cpu(img, *lut, colour_fix_preset, halation, grain_strength, 4,
                                   wb_shift_r, wb_shift_b);
        res.engine = "cpu";
        res.glow_ms = cst.glow_ms;
        res.render_ms = cst.render_ms;
        res.total_ms = duration<double, std::milli>(steady_clock::now() - t_all).count();
        return res;
    }

    void shutdown() noexcept {
        if (gpu_) {
            gpu_->shutdown();
            gpu_.reset();
        }
        gpu_attempted_ = false;
    }

private:
    std::unique_ptr<GpuFilmRenderer> gpu_;
    bool gpu_attempted_ = false;
};

}  // namespace fb
