#pragma once
// FilmBox Native — dual-mode 25fps preview + full-res 8MP still libcamera engine.
// Preserves FilmBox's three non-negotiables:
//   1. 1640x1232 2x2 binned sensor -> 320x170 preview (>=25 fps, no FrameDurationLimits AE clamp)
//   2. Pause-without-teardown for 8MP still (keep CameraManager & Camera acquired)
//   3. Full-resolution 3280x2464 still (no silent 2MP fallback; retry once then fail loudly)

#include "fb_geometry.hpp"
#include "fb_os.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fb {

struct PreviewFrame {
    uint32_t w = 0;
    uint32_t h = 0;
    bool bgr = false;             // true if pixels are BGR instead of RGB
    std::vector<uint8_t> pixels;  // tightly packed w * h * 3
    size_t received = 0;          // total completed requests drained in this poll
    size_t dropped = 0;           // skipped stale requests in this poll
};

struct VideoFrame {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> yuv420;  // tightly packed I420: Y (w*h) + U (w*h/4) + V (w*h/4)
    size_t received = 0;
    size_t dropped = 0;
};

struct HdrBracketData {
    RgbImage dark_small;              // 1/4-scale (~820x616) -2 EV dark frame aligned to cropped still FOV
    double actual_stops = 0.0;        // measured log2((exp0*gain0)/(exp_dark*gain_dark))
    double actual_stops_total = 0.0;  // measured log2((exp0*gain0*dg0)/(exp_dark*gain_dark*dg_dark))
    double bracket_ms = 0.0;
    int bracket_frames = 0;
    int32_t dark_exposure_us = 0;
    float dark_analogue_gain = 0.0f;
    float dark_digital_gain = 0.0f;
    float dark_colour_gains[2]{0.0f, 0.0f};
    int32_t dark_colour_temp = 0;
    float dark_lux = 0.0f;
    // 0 EV still frame metadata snapshot (for diagnostics / HDR raw dump)
    int32_t ev0_exposure_us = 0;
    float ev0_analogue_gain = 0.0f;
    float ev0_digital_gain = 0.0f;
    float ev0_colour_gains[2]{0.0f, 0.0f};
    int32_t ev0_colour_temp = 0;
    float ev0_lux = 0.0f;
};

struct StillCaptureResult {
    RgbImage image;               // tightly packed RGB888 (already cropped if requested)
    HdrBracketData hdr_bracket;   // populated when capture_hdr_bracket=true and sensor delivers dark frame
    uint32_t raw_w = 0;
    uint32_t raw_h = 0;
    double stop_preview_ms = 0.0;
    double config_still_ms = 0.0;
    double ae_wait_ms = 0.0;
    double copy_ms = 0.0;
    double resume_preview_ms = 0.0;
    double total_ms = 0.0;
    int ae_frames = 0;
    int32_t exposure_us = 0;
    float analogue_gain = 0.0f;
};

struct CameraInitInfo {
    std::string camera_id;
    std::string config_file;
    std::string tuning_file;
    std::string preview_format;
    uint32_t preview_w = 0;
    uint32_t preview_h = 0;
    uint32_t preview_stride = 0;
    uint32_t preview_buffers = 0;
    bool hw_rotate180 = false;
    double manager_start_ms = 0.0;
    double preview_start_ms = 0.0;
};

class CameraEngine {
public:
    CameraEngine();
    ~CameraEngine();

    CameraEngine(const CameraEngine &) = delete;
    CameraEngine &operator=(const CameraEngine &) = delete;

    // Resolve low-memory.yaml + optional custom imx219.json, start CameraManager,
    // acquire camera, and start 1640x1232 -> 226x170 (4:3 full FOV) or 320x170 (wide) preview stream.
    CameraInitInfo start(const std::filesystem::path &exe_dir,
                         int rotation,
                         double zoom,
                         bool full43_preview = true,
                         double ev = 0.0,
                         int wb_mode = 0);

    // Non-blocking drain of completed preview frames; copies latest into `out` and
    // recycles all requests immediately so camera buffers never stall.
    bool poll_preview(PreviewFrame &out);

    // Update live preview digital zoom (applied in full 3280x2464 ScalerCrop coords).
    void set_zoom(double zoom);

    // Update live hardware ISP Exposure Compensation (-2.0..+2.0 EV) and AWB preset (0..5).
    void set_exposure_wb(double ev, int wb_mode);

    // Switch preview framing between 4:3 full sensor FOV (226x170, un-zoomed) and wide fill (320x170).
    void set_full43_preview(bool full43);

    // Change rotation (0 or 180) by reconfiguring preview without tearing down CameraManager.
    void set_rotation(int rotation);

    // Pause preview (keep CameraManager & Camera acquired), capture still at full resolution
    // (3280x2464 for 8MP/1080P, explicit 2MP/VGA only when selected), optionally capture a
    // physical -2 EV 1/4-scale HDR dark bracket directly from the still DMA-BUF (zero extra 24 MB
    // allocation!), release still CMA, optionally run `on_paused_image` while camera is paused,
    // then resume 25fps preview (~41 ms).
    // Never silently downgrades 8MP to 2MP on ENOMEM: retries once, restores preview, and throws.
    StillCaptureResult capture_still(uint32_t target_w,
                                     uint32_t target_h,
                                     double zoom,
                                     int ae_budget_ms = 260,
                                     std::function<void(RgbImage &, const HdrBracketData &)> on_paused_image = {},
                                     bool capture_hdr_bracket = false);

    // Pause/resume preview stream without tearing down CameraManager/Camera (used by Gallery).
    void pause_preview() noexcept;
    void resume_preview();

    // Switch stream to binned-sensor YUV420 for hardware H.264 recording, poll frames, then resume preview.
    void start_video(uint32_t target_w,
                     uint32_t target_h,
                     double zoom,
                     uint32_t *actual_w = nullptr,
                     uint32_t *actual_h = nullptr);
    bool poll_video_yuv(VideoFrame &out);
    void stop_video_and_resume_preview();

    void shutdown() noexcept;

    uint32_t preview_w() const noexcept;
    uint32_t preview_h() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Locate bundled config/low-memory.yaml (respects LIBCAMERA_RPI_CONFIG_FILE / FILMBOX_LOWMEM_YAML).
std::optional<std::filesystem::path> resolve_low_memory_yaml(const std::filesystem::path &exe_dir);

}  // namespace fb
