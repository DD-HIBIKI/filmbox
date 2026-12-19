// Head-to-head 8MP film renderer benchmark:
// 4-core NEON CPU vs VC4 EGL/GLES2 GPU (Linear GBM EGLImage / PBO / Sync) + visual parity (MAE).

#include "fb_film_cpu.hpp"
#include "fb_film_gpu.hpp"
#include "fb_log.hpp"
#include "fb_lut.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

static void compare_images(const char *tag, const fb::RgbImage &a, const fb::RgbImage &b) {
    if (a.w != b.w || a.h != b.h || a.pixels.size() != b.pixels.size()) {
        std::printf("PARITY %s MISMATCH_SIZE\n", tag);
        return;
    }
    uint64_t sum = 0;
    int mx = 0;
    uint64_t over4 = 0;
    const size_t n = a.pixels.size();
    for (size_t i = 0; i < n; ++i) {
        int d = std::abs(static_cast<int>(a.pixels[i]) - static_cast<int>(b.pixels[i]));
        sum += static_cast<uint64_t>(d);
        if (d > mx) mx = d;
        if (d > 4) ++over4;
    }
    double mae = static_cast<double>(sum) / static_cast<double>(n);
    double pct_over4 = 100.0 * static_cast<double>(over4) / static_cast<double>(n);
    std::printf("PARITY %s mae=%.3f max_diff=%d over4=%.3f%%\n", tag, mae, mx, pct_over4);
}

// A flat midtone isolates grain from scene contrast and LUT interpolation.
// Cross several 251-pixel periods and both full and partial 512-pixel tiles.
static bool check_grain(const fb::CubeLut &lut) {
    fb::GpuFilmRenderer gpu;
    fb::GpuFilmOptions opts;
    opts.zero_copy_src = true;
    std::string err;
    if (!gpu.init(opts, &err)) {
        std::cerr << "GPU init failed: " << err << "\n";
        return false;
    }
    fb::RgbImage cpu;
    cpu.w = 1031;
    cpu.h = 777;
    const size_t count = static_cast<size_t>(cpu.w) * cpu.h;
    cpu.pixels.assign(count * 3u, 98u);
    auto device = cpu;
    fb::render_film_cpu(cpu, lut, 2, false);
    gpu.render(device, lut, 2, false);

    double sx = 0, sy = 0, xx = 0, yy = 0, xy = 0;
    for (size_t i = 0; i < count; ++i) {
        const double x = cpu.pixels[3 * i + 1];
        const double y = device.pixels[3 * i + 1];
        sx += x;
        sy += y;
        xx += x * x;
        yy += y * y;
        xy += x * y;
    }
    const double n = static_cast<double>(count);
    xx -= sx * sx / n;
    yy -= sy * sy / n;
    if (xx <= 0 || yy <= 0) {
        std::cerr << "No measurable grain on midtone patch\n";
        return false;
    }
    const double corr = (xy - sx * sy / n) / std::sqrt(xx * yy);
    const double ratio = std::sqrt(yy / xx);
    std::printf("GRAIN backend=%s correlation=%.4f gpu_cpu_std_ratio=%.4f\n",
                gpu.active_read_backend(), corr, ratio);
    // Allow 8-bit rounding differences while rejecting unrelated grain patterns.
    return corr > 0.90 && std::abs(ratio - 1.0) < 0.10;
}

int main(int argc, char **argv) {
    std::string cube_path = (argc > 1) ? argv[1] : "/usr/share/filmbox/luts/fuji_classic_chrome.cube";
    if (!std::filesystem::is_regular_file(cube_path)) {
        std::cerr << "Missing LUT: " << cube_path << "\n";
        return 1;
    }

    auto lut = fb::load_cube_lut(cube_path);
    std::printf("LUT %s size=%d^3 mono=%d\n", cube_path.c_str(), lut.size, lut.is_monochrome ? 1 : 0);
    if (argc > 2 && std::string(argv[2]) == "--check-grain") {
        return check_grain(lut) ? 0 : 1;
    }

    fb::RgbImage base;
    base.w = fb::kSensorW;
    base.h = fb::kSensorH;
    base.pixels.resize(static_cast<size_t>(base.w) * base.h * 3u);
    for (uint32_t y = 0; y < base.h; ++y) {
        uint8_t *row = base.pixels.data() + static_cast<size_t>(y) * base.w * 3u;
        for (uint32_t x = 0; x < base.w; ++x) {
            bool bright = (x > 1200 && x < 1800 && y > 400 && y < 900);
            row[x * 3 + 0] = bright ? 245 : static_cast<uint8_t>((x * 255) / base.w);
            row[x * 3 + 1] = bright ? 240 : static_cast<uint8_t>((y * 180) / base.h);
            row[x * 3 + 2] = bright ? 250 : static_cast<uint8_t>(200 - (y * 100) / base.h);
        }
    }

    // 1. CPU reference (4-core NEON)
    fb::RgbImage cpu_out = base;
    auto cpu_st = fb::render_film_cpu(cpu_out, lut, 2, true, fb::kDefaultGrainStrength, 4);
    std::printf("CPU_4CORE glow=%.1fms render=%.1fms total=%.1fms %s | %s\n",
                cpu_st.glow_ms, cpu_st.render_ms, cpu_st.total_ms,
                fb::proc_mem_str().c_str(), fb::mem_snapshot().c_str());

    // 2. VC4 GPU modes
    struct Case {
        const char *name;
        fb::GpuFilmOptions opts;
    };
    const Case cases[] = {
        {"512_sync_up4",    {512,  fb::GpuReadMode::Sync,     false, true,  false}},
        {"512_pbo_up4",     {512,  fb::GpuReadMode::Pbo,      false, true,  false}},
        {"512_eglimg_dst",  {512,  fb::GpuReadMode::EglImage, false, true,  false}},
        {"512_eglimg_both", {512,  fb::GpuReadMode::EglImage, false, true,  true}},
        {"1024_eglimg_dst", {1024, fb::GpuReadMode::EglImage, false, true,  false}},
        {"1024_eglimg_both",{1024, fb::GpuReadMode::EglImage, false, true,  true}},
    };

    for (const auto &c : cases) {
        fb::GpuFilmRenderer gpu;
        std::string err;
        auto t_init = std::chrono::steady_clock::now();
        if (!gpu.init(c.opts, &err)) {
            std::printf("GPU %-17s INIT_FAILED: %s\n", c.name, err.c_str());
            continue;
        }
        double init_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t_init).count();

        for (int run = 1; run <= 2; ++run) {
            fb::RgbImage work = base;
            auto st = gpu.render(work, lut, 2, true, fb::kDefaultGrainStrength);
            std::printf("GPU %-17s run=%d init=%.0fms glow=%.1fms up=%.1fms draw=%.1fms read=%.1fms total=%.1fms (mode=%s zsrc=%d tiles=%d) %s | %s\n",
                        c.name, run, run == 1 ? init_ms : 0.0,
                        st.glow_ms, st.upload_ms, st.draw_ms, st.readback_ms, st.total_ms,
                        st.read_backend, st.zero_copy_src ? 1 : 0, st.tiles,
                        fb::proc_mem_str().c_str(), fb::mem_snapshot().c_str());
            if (run == 2 && (std::string(c.name) == "512_eglimg_dst" || std::string(c.name) == "512_eglimg_both")) {
                compare_images(c.name, work, cpu_out);
            }
        }
        gpu.shutdown();
    }
    return 0;
}
