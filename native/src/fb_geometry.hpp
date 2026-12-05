#pragma once
// FilmBox Native — sensor geometry, ScalerCrop zoom math, and deterministic software crop.
// Enforces AGENTS.md camera rules:
//   - Preview ScalerCrop is always computed in full 3280x2464 pixel-array coordinates.
//   - Still capture always captures full 3280x2464 and applies zoom/aspect crop in software.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fb {

inline constexpr uint32_t kSensorW = 3280;
inline constexpr uint32_t kSensorH = 2464;
inline constexpr uint32_t kPreviewW = 320;
inline constexpr uint32_t kPreviewH = 170;
inline constexpr uint32_t kPreviewFull43W = 226;  // 226x170 = 1.3294:1 (~4:3), exact 1:1 sensor FOV at 170px LCD height
inline constexpr uint32_t kPreviewSensorW = 1640;
inline constexpr uint32_t kPreviewSensorH = 1232;

struct CropRect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
};

// Centred even-aligned rectangle of `aspect` shrunk by `factor` (1.0 = full frame).
// Mirrors CameraStream._rect_in in filmbox.py:2780-2791.
inline CropRect rect_in(uint32_t sw, uint32_t sh, double aspect, double factor) {
    if (sw < 2 || sh < 2 || aspect <= 0.0 || factor <= 0.0) {
        return {0, 0, sw, sh};
    }
    double w = static_cast<double>(sw) * factor;
    double h = w / aspect;
    if (h > static_cast<double>(sh) * factor) {
        h = static_cast<double>(sh) * factor;
        w = h * aspect;
    }
    uint32_t iw = std::max<uint32_t>(2, (static_cast<uint32_t>(w) / 2u) * 2u);
    uint32_t ih = std::max<uint32_t>(2, (static_cast<uint32_t>(h) / 2u) * 2u);
    iw = std::min(iw, sw & ~1u);
    ih = std::min(ih, sh & ~1u);
    uint32_t ix = ((sw - iw) / 2u / 2u) * 2u;
    uint32_t iy = ((sh - ih) / 2u / 2u) * 2u;
    return {ix, iy, iw, ih};
}

// Compute libcamera ScalerCrop in full 3280x2464 pixel-array coordinates for preview.
inline CropRect preview_scaler_crop(uint32_t view_w, uint32_t view_h, double zoom) {
    if (zoom < 1.0) zoom = 1.0;
    // Full 4:3 preview at 1.0x uses the entire 3280x2464 pixel array with zero vertical crop!
    if (zoom <= 1.001 && view_w == kPreviewFull43W && view_h == kPreviewH) {
        return {0, 0, kSensorW, kSensorH};
    }
    double aspect = (view_w > 0 && view_h > 0)
                        ? static_cast<double>(view_w) / static_cast<double>(view_h)
                        : static_cast<double>(kPreviewW) / static_cast<double>(kPreviewH);
    return rect_in(kSensorW, kSensorH, aspect, 1.0 / zoom);
}

struct RgbImage {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> pixels;  // tightly packed RGB888 (w * h * 3)

    bool empty() const { return w == 0 || h == 0 || pixels.size() < static_cast<size_t>(w) * h * 3; }
};

// Bilinear downscale / resize for RGB888 (used when cropped still > target resolution).
inline RgbImage resize_rgb_bilinear(const RgbImage &src, uint32_t dst_w, uint32_t dst_h) {
    RgbImage dst;
    dst.w = dst_w;
    dst.h = dst_h;
    dst.pixels.resize(static_cast<size_t>(dst_w) * dst_h * 3);
    if (src.empty() || dst_w == 0 || dst_h == 0) return dst;

    const double sx = static_cast<double>(src.w) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(src.h) / static_cast<double>(dst_h);
    const uint32_t sw = src.w;
    const uint32_t sh = src.h;

    for (uint32_t y = 0; y < dst_h; ++y) {
        double fy = (static_cast<double>(y) + 0.5) * sy - 0.5;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, static_cast<int>(sh) - 1);
        int y1 = std::min(y0 + 1, static_cast<int>(sh) - 1);
        double wy = std::clamp(fy - y0, 0.0, 1.0);
        const uint8_t *row0 = src.pixels.data() + static_cast<size_t>(y0) * sw * 3;
        const uint8_t *row1 = src.pixels.data() + static_cast<size_t>(y1) * sw * 3;
        uint8_t *out = dst.pixels.data() + static_cast<size_t>(y) * dst_w * 3;
        for (uint32_t x = 0; x < dst_w; ++x) {
            double fx = (static_cast<double>(x) + 0.5) * sx - 0.5;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, static_cast<int>(sw) - 1);
            int x1 = std::min(x0 + 1, static_cast<int>(sw) - 1);
            double wx = std::clamp(fx - x0, 0.0, 1.0);
            const uint8_t *p00 = row0 + x0 * 3;
            const uint8_t *p10 = row0 + x1 * 3;
            const uint8_t *p01 = row1 + x0 * 3;
            const uint8_t *p11 = row1 + x1 * 3;
            for (int c = 0; c < 3; ++c) {
                double top = p00[c] + (p10[c] - p00[c]) * wx;
                double bot = p01[c] + (p11[c] - p01[c]) * wx;
                int v = static_cast<int>(std::lround(top + (bot - top) * wy));
                out[x * 3 + c] = static_cast<uint8_t>(std::clamp(v, 0, 255));
            }
        }
    }
    return dst;
}

// Deterministic software crop & optional downscale for zoom and non-4:3 presets (e.g., 1080P).
// Mirrors CameraStream._crop_file in filmbox.py:2831-2847.
inline RgbImage crop_still_rgb(RgbImage &&img, uint32_t target_w, uint32_t target_h, double zoom) {
    if (img.empty()) return std::move(img);
    if (zoom < 1.0) zoom = 1.0;
    const double target_aspect = static_cast<double>(target_w) / static_cast<double>(target_h);
    const double sensor_aspect = static_cast<double>(img.w) / static_cast<double>(img.h);

    if (zoom <= 1.0001 && std::abs(target_aspect - sensor_aspect) < 1e-3 &&
        img.w <= target_w && img.h <= target_h) {
        return std::move(img);
    }

    CropRect r = rect_in(img.w, img.h, target_aspect, 1.0 / zoom);
    RgbImage cropped;
    if (r.x == 0 && r.y == 0 && r.w == img.w && r.h == img.h) {
        cropped = std::move(img);
    } else {
        cropped.w = r.w;
        cropped.h = r.h;
        cropped.pixels.resize(static_cast<size_t>(r.w) * r.h * 3);
        const size_t src_stride = static_cast<size_t>(img.w) * 3;
        const size_t dst_stride = static_cast<size_t>(r.w) * 3;
        for (uint32_t y = 0; y < r.h; ++y) {
            std::memcpy(cropped.pixels.data() + static_cast<size_t>(y) * dst_stride,
                        img.pixels.data() + static_cast<size_t>(r.y + y) * src_stride + r.x * 3,
                        dst_stride);
        }
    }
    if (cropped.w > target_w || cropped.h > target_h) {
        return resize_rgb_bilinear(cropped, target_w, target_h);
    }
    return cropped;
}

}  // namespace fb
