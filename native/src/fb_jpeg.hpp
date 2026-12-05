#pragma once
// FilmBox Native — SIMD libturbojpeg encoder with atomic disk publication.
// Uses libturbojpeg (NEON-accelerated on ARM64) instead of scalar libjpeg scanline loops.

#include "fb_geometry.hpp"
#include "fb_hdr.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace fb {

enum class PixelOrder {
    RGB,
    BGR,
    RGBA,
    BGRA,
    GRAY,
};

struct JpegEncodeResult {
    size_t bytes = 0;
    size_t gainmap_bytes = 0;
    double encode_ms = 0.0;
    double write_ms = 0.0;
};

// Compress pixel buffer to in-memory JPEG bytes via libturbojpeg (supports RGB/BGR/RGBA/BGRA/GRAY).
std::vector<uint8_t> encode_jpeg_memory(const uint8_t *pixels,
                                        uint32_t w,
                                        uint32_t h,
                                        uint32_t stride_bytes,
                                        PixelOrder order,
                                        int quality = 93);

// Atomically write raw bytes to disk (mkstemp + fchmod 0644 + fsync + rename).
void write_bytes_atomic(const uint8_t *data, size_t len, const std::filesystem::path &path);

// Compress pixel buffer via libturbojpeg and publish atomically (mkstemp + fsync + rename).
// Never leaves partial or corrupt JPEGs on disk if interrupted.
JpegEncodeResult save_jpeg_atomic(const uint8_t *pixels,
                                  uint32_t w,
                                  uint32_t h,
                                  uint32_t stride_bytes,
                                  PixelOrder order,
                                  const std::filesystem::path &path,
                                  int quality = 93);

inline JpegEncodeResult save_jpeg_atomic(const RgbImage &img,
                                         const std::filesystem::path &path,
                                         int quality = 93) {
    return save_jpeg_atomic(img.pixels.data(), img.w, img.h, img.w * 3u, PixelOrder::RGB, path, quality);
}

// Encode primary SDR RGB888 + grayscale Gain Map into a native ISO 21496-1 + MPF + Ultra HDR JPEG
// and publish atomically to disk.
JpegEncodeResult save_ultrahdr_jpeg_atomic(const RgbImage &primary_rgb,
                                           const GainMapResult &gain_map,
                                           const std::filesystem::path &path,
                                           int primary_quality = 93,
                                           int gainmap_quality = 88);

}  // namespace fb
