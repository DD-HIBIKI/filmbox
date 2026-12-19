#include "fb_jpeg.hpp"

#include <turbojpeg.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fb {

namespace {

struct TjHandle {
    tjhandle h = nullptr;
    TjHandle() : h(tjInitCompress()) {
        if (!h) throw std::runtime_error("tjInitCompress failed");
    }
    ~TjHandle() {
        if (h) tjDestroy(h);
    }
    TjHandle(const TjHandle &) = delete;
    TjHandle &operator=(const TjHandle &) = delete;
};

struct TjBuffer {
    unsigned char *ptr = nullptr;
    unsigned long size = 0;
    ~TjBuffer() {
        if (ptr) tjFree(ptr);
    }
    TjBuffer() = default;
    TjBuffer(const TjBuffer &) = delete;
    TjBuffer &operator=(const TjBuffer &) = delete;
};

int to_tjpf(PixelOrder order) {
    switch (order) {
        case PixelOrder::RGB: return TJPF_RGB;
        case PixelOrder::BGR: return TJPF_BGR;
        case PixelOrder::RGBA: return TJPF_RGBA;
        case PixelOrder::BGRA: return TJPF_BGRA;
        case PixelOrder::GRAY: return TJPF_GRAY;
    }
    return TJPF_RGB;
}

uint32_t bytes_per_pixel(PixelOrder order) {
    switch (order) {
        case PixelOrder::RGB:
        case PixelOrder::BGR: return 3;
        case PixelOrder::RGBA:
        case PixelOrder::BGRA: return 4;
        case PixelOrder::GRAY: return 1;
    }
    return 3;
}

}  // namespace

std::vector<uint8_t> encode_jpeg_memory(const uint8_t *pixels,
                                        uint32_t w,
                                        uint32_t h,
                                        uint32_t stride_bytes,
                                        PixelOrder order,
                                        int quality) {
    if (!pixels || w == 0 || h == 0) {
        throw std::runtime_error("encode_jpeg_memory: empty image");
    }
    const uint32_t bpp = bytes_per_pixel(order);
    const uint32_t min_stride = w * bpp;
    const uint32_t pitch = stride_bytes == 0 ? min_stride : stride_bytes;
    if (pitch < min_stride) {
        throw std::runtime_error("encode_jpeg_memory: stride smaller than row width");
    }

    const int clamped_q = std::clamp(quality, 1, 100);
    const int subsamp = (order == PixelOrder::GRAY) ? TJSAMP_GRAY : TJSAMP_422;

    TjHandle enc;
    TjBuffer out;
    int rc = tjCompress2(enc.h,
                         pixels,
                         static_cast<int>(w),
                         static_cast<int>(pitch),
                         static_cast<int>(h),
                         to_tjpf(order),
                         &out.ptr,
                         &out.size,
                         subsamp,
                         clamped_q,
                         TJFLAG_FASTDCT);
    if (rc != 0 || !out.ptr || out.size == 0) {
        const char *err = tjGetErrorStr2(enc.h);
        throw std::runtime_error(std::string("tjCompress2 failed: ") + (err ? err : "unknown"));
    }
    return std::vector<uint8_t>(out.ptr, out.ptr + out.size);
}

void write_bytes_atomic(const uint8_t *data, size_t len, const std::filesystem::path &path) {
    namespace fs = std::filesystem;
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path());
    }
    // Hidden temp file in destination directory so galleries/HTTP never observe partial files.
    const std::string tmpl = (path.parent_path() / ("." + path.filename().string() + ".tmp.XXXXXX")).string();
    std::vector<char> tmp_buf(tmpl.begin(), tmpl.end());
    tmp_buf.push_back('\0');
    int fd = ::mkstemp(tmp_buf.data());
    if (fd < 0) {
        throw std::runtime_error(std::string("mkstemp failed for JPEG: ") + std::strerror(errno));
    }

    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    (void)::fchmod(fd, 0644);
    int sync_rc = ::fsync(fd);
    int close_rc = ::close(fd);
    if (written != len || sync_rc < 0 || close_rc < 0) {
        ::unlink(tmp_buf.data());
        throw std::runtime_error("atomic JPEG write/fsync failed");
    }
    if (::rename(tmp_buf.data(), path.c_str()) < 0) {
        int saved = errno;
        ::unlink(tmp_buf.data());
        throw std::runtime_error(std::string("atomic JPEG rename failed: ") + std::strerror(saved));
    }
}

JpegEncodeResult save_jpeg_atomic(const uint8_t *pixels,
                                  uint32_t w,
                                  uint32_t h,
                                  uint32_t stride_bytes,
                                  PixelOrder order,
                                  const std::filesystem::path &path,
                                  int quality) {
    using namespace std::chrono;
    const auto t0 = steady_clock::now();
    std::vector<uint8_t> jpg = encode_jpeg_memory(pixels, w, h, stride_bytes, order, quality);
    const auto t1 = steady_clock::now();
    write_bytes_atomic(jpg.data(), jpg.size(), path);
    const auto t2 = steady_clock::now();

    JpegEncodeResult res;
    res.bytes = jpg.size();
    res.encode_ms = duration<double, std::milli>(t1 - t0).count();
    res.write_ms = duration<double, std::milli>(t2 - t1).count();
    return res;
}

JpegEncodeResult save_ultrahdr_jpeg_atomic(const std::vector<uint8_t> &primary_jpg,
                                           const GainMapResult &gain_map,
                                           const std::filesystem::path &path,
                                           int gainmap_quality) {
    using namespace std::chrono;
    if (primary_jpg.empty()) throw std::runtime_error("empty primary JPEG");
    const auto t0 = steady_clock::now();
    if (gain_map.gray.empty() || gain_map.w == 0 || gain_map.h == 0) {
        write_bytes_atomic(primary_jpg.data(), primary_jpg.size(), path);
        JpegEncodeResult res;
        res.bytes = primary_jpg.size();
        res.write_ms = duration<double, std::milli>(steady_clock::now() - t0).count();
        return res;
    }
    std::vector<uint8_t> gm_jpg = encode_jpeg_memory(
        gain_map.gray.data(), gain_map.w, gain_map.h, gain_map.w, PixelOrder::GRAY, gainmap_quality);
    std::vector<uint8_t> uhdr = assemble_ultrahdr_jpeg(primary_jpg, gm_jpg, gain_map.max_stops);
    const auto t1 = steady_clock::now();

    write_bytes_atomic(uhdr.data(), uhdr.size(), path);
    const auto t2 = steady_clock::now();

    JpegEncodeResult res;
    res.bytes = uhdr.size();
    res.gainmap_bytes = gm_jpg.size();
    res.encode_ms = duration<double, std::milli>(t1 - t0).count();
    res.write_ms = duration<double, std::milli>(t2 - t1).count();
    return res;
}

}  // namespace fb
