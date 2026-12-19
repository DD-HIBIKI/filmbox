#include "fb_camera.hpp"
#include "fb_log.hpp"
#include "fb_settings.hpp"

#include <libcamera/control_ids.h>
#include <libcamera/formats.h>
#include <libcamera/libcamera.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>

namespace fb {

using namespace std::chrono;
using namespace libcamera;

std::optional<std::filesystem::path> resolve_low_memory_yaml(const std::filesystem::path &exe_dir) {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    if (const char *env = std::getenv("FILMBOX_LOWMEM_YAML"); env && *env) {
        candidates.emplace_back(env);
    }
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir / "config" / "low-memory.yaml");
        candidates.push_back(exe_dir.parent_path() / "config" / "low-memory.yaml");
        candidates.push_back(exe_dir.parent_path() / "low-memory.yaml");
    }
    candidates.emplace_back("/usr/share/filmbox/low-memory.yaml");
    candidates.emplace_back("/usr/share/filmbox/config/low-memory.yaml");
    for (const auto &p : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return p;
    }
    return std::nullopt;
}

namespace {

void require_lc(int rc, const char *op) {
    if (rc < 0) {
        throw std::system_error(-rc, std::generic_category(), op);
    }
}

bool is_enomem_error(int rc) {
    return rc == -ENOMEM;
}

double elapsed_ms(steady_clock::time_point t0) {
    return duration<double, std::milli>(steady_clock::now() - t0).count();
}

void dma_sync_fd(int fd, uint64_t flags) {
    dma_buf_sync s{};
    s.flags = flags;
    int rc = 0;
    do {
        rc = ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    if (rc < 0) {
        throw std::runtime_error(std::string("DMA_BUF_IOCTL_SYNC failed: ") + std::strerror(errno));
    }
}

// Keep all reads within the caller's DMA_BUF_SYNC interval. Workers own
// disjoint output rows and finish before queueRequest can reuse the buffer.
template <class Copy>
void copy_still_bands(uint32_t rows, Copy copy) {
    if (rows < 256u) {
        copy(0u, rows);
        return;
    }
    std::array<std::future<void>, 3> workers;
    const uint32_t band = rows / 4u;
    for (uint32_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::async(copy, i * band, (i + 1u) * band);
    }
    copy(3u * band, rows);
    for (auto &worker : workers) worker.get();
}

// Strip row padding and handle the optional 180-degree and BGR fallbacks.
void copy_packed_rgb(const uint8_t *src,
                     size_t src_len,
                     uint32_t w,
                     uint32_t h,
                     uint32_t stride,
                     bool swap_rb,
                     bool rotate_180,
                     std::vector<uint8_t> &dst) {
    if (w == 0 || h == 0) {
        throw std::runtime_error("empty RGB frame");
    }
    const size_t row_bytes = static_cast<size_t>(w) * 3u;
    if (stride < row_bytes || src_len < static_cast<size_t>(h - 1) * stride + row_bytes) {
        throw std::runtime_error("short RGB DMA buffer or invalid stride");
    }
    dst.resize(row_bytes * h);

    if (!swap_rb && !rotate_180) {
        copy_still_bands(h, [&](uint32_t first, uint32_t last) {
            if (stride == row_bytes) {
                std::memcpy(dst.data() + first * row_bytes, src + first * row_bytes,
                            row_bytes * (last - first));
                return;
            }
            for (uint32_t y = first; y < last; ++y) {
                std::memcpy(dst.data() + static_cast<size_t>(y) * row_bytes,
                            src + static_cast<size_t>(y) * stride,
                            row_bytes);
            }
        });
        return;
    }

    // Read each uncached CMA DMA-BUF row sequentially once via std::memcpy into a tiny L1-hot
    // line buffer before reversing / R-B swapping (avoids backwards byte-by-byte DMA reads!).
    std::vector<uint8_t> line_buf(row_bytes);
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t sy = rotate_180 ? (h - 1 - y) : y;
        std::memcpy(line_buf.data(), src + static_cast<size_t>(sy) * stride, row_bytes);
        const uint8_t *srow = line_buf.data();
        uint8_t *drow = dst.data() + static_cast<size_t>(y) * row_bytes;
        if (!rotate_180 && swap_rb) {
            for (uint32_t x = 0; x < w; ++x) {
                drow[x * 3 + 0] = srow[x * 3 + 2];
                drow[x * 3 + 1] = srow[x * 3 + 1];
                drow[x * 3 + 2] = srow[x * 3 + 0];
            }
        } else if (rotate_180 && !swap_rb) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t sx = w - 1 - x;
                drow[x * 3 + 0] = srow[sx * 3 + 0];
                drow[x * 3 + 1] = srow[sx * 3 + 1];
                drow[x * 3 + 2] = srow[sx * 3 + 2];
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t sx = w - 1 - x;
                drow[x * 3 + 0] = srow[sx * 3 + 2];
                drow[x * 3 + 1] = srow[sx * 3 + 1];
                drow[x * 3 + 2] = srow[sx * 3 + 0];
            }
        }
    }
}

void copy_plane_2d(const uint8_t *src,
                   size_t src_len,
                   uint32_t w,
                   uint32_t h,
                   uint32_t stride,
                   bool rotate_180,
                   uint8_t *dst) {
    if (w == 0 || h == 0 || stride < w || src_len < static_cast<size_t>(h - 1) * stride + w) {
        throw std::runtime_error("short YUV420 plane or invalid stride");
    }
    if (!rotate_180) {
        if (stride == w) {
            std::memcpy(dst, src, static_cast<size_t>(w) * h);
        } else {
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * w,
                            src + static_cast<size_t>(y) * stride,
                            w);
            }
        }
        return;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *srow = src + static_cast<size_t>(h - 1 - y) * stride;
        uint8_t *drow = dst + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            drow[x] = srow[w - 1 - x];
        }
    }
}

void copy_packed_yuv420(const std::vector<std::unique_ptr<MmapRegion>> &planes,
                        uint32_t w,
                        uint32_t h,
                        uint32_t y_stride,
                        bool rotate_180,
                        std::vector<uint8_t> &dst) {
    if (w == 0 || h == 0 || (w & 1u) != 0 || (h & 1u) != 0) {
        throw std::runtime_error("invalid YUV420 dimensions");
    }
    const uint32_t cw = w / 2u;
    const uint32_t ch = h / 2u;
    const uint32_t uv_stride = y_stride / 2u;
    const size_t y_bytes = static_cast<size_t>(w) * h;
    const size_t uv_bytes = static_cast<size_t>(cw) * ch;
    dst.resize(y_bytes + uv_bytes * 2u);

    if (planes.size() >= 3) {
        copy_plane_2d(planes[0]->data(), planes[0]->length, w, h, y_stride, rotate_180, dst.data());
        copy_plane_2d(planes[1]->data(), planes[1]->length, cw, ch, uv_stride, rotate_180, dst.data() + y_bytes);
        copy_plane_2d(planes[2]->data(), planes[2]->length, cw, ch, uv_stride, rotate_180,
                      dst.data() + y_bytes + uv_bytes);
    } else if (planes.size() == 1) {
        const size_t src_y_size = static_cast<size_t>(y_stride) * h;
        const size_t src_uv_size = static_cast<size_t>(uv_stride) * ch;
        if (planes[0]->length < src_y_size + src_uv_size * 2u) {
            throw std::runtime_error("short single-plane YUV420 DMA buffer");
        }
        const uint8_t *base = planes[0]->data();
        copy_plane_2d(base, src_y_size, w, h, y_stride, rotate_180, dst.data());
        copy_plane_2d(base + src_y_size, src_uv_size, cw, ch, uv_stride, rotate_180, dst.data() + y_bytes);
        copy_plane_2d(base + src_y_size + src_uv_size, src_uv_size, cw, ch, uv_stride, rotate_180,
                      dst.data() + y_bytes + uv_bytes);
    } else {
        throw std::runtime_error("unexpected YUV420 plane count: " + std::to_string(planes.size()));
    }
}

void copy_hdr_rows(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride,
                   bool swap_rb, bool rotate_180, CropRect crop, RgbImage &dst,
                   uint32_t first, uint32_t last);

// Direct 1/4-scale RGB888 exact box-average downsample straight from an 8MP DMA-BUF inside the exact
// `crop` region matching crop_still_rgb(). Allocates only ~1.5 MB (820x616) instead of a second 24.2 MB buffer!
// IMPORTANT: DMA-BUF mmap on VC4/CMA is uncached ARM memory — each source row MUST be copied forward
// sequentially via std::memcpy into an L1-resident line buffer before horizontal accumulation!
void copy_downsampled_rgb_crop(const uint8_t *src,
                               size_t src_len,
                               uint32_t w,
                               uint32_t h,
                               uint32_t stride,
                               bool swap_rb,
                               bool rotate_180,
                               CropRect crop,
                               RgbImage &dst) {
    if (w == 0 || h == 0 || crop.w == 0 || crop.h == 0) return;
    const size_t row_bytes = static_cast<size_t>(w) * 3u;
    if (stride < row_bytes || src_len < static_cast<size_t>(h - 1) * stride + row_bytes) {
        throw std::runtime_error("short RGB DMA buffer in HDR bracket downsample");
    }
    const uint32_t gw = std::max<uint32_t>(32u, crop.w / 4u);
    const uint32_t gh = std::max<uint32_t>(24u, crop.h / 4u);
    dst.w = gw;
    dst.h = gh;
    dst.pixels.resize(static_cast<size_t>(gw) * gh * 3u);
    copy_still_bands(gh, [&](uint32_t first, uint32_t last) {
        copy_hdr_rows(src, w, h, stride, swap_rb, rotate_180, crop, dst, first, last);
    });
}

void copy_hdr_rows(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride,
                   bool swap_rb, bool rotate_180, CropRect crop, RgbImage &dst,
                   uint32_t first, uint32_t last) {
    const uint32_t gw = dst.w, gh = dst.h;
    const uint32_t phys_x0 = rotate_180 ? (w - (crop.x + crop.w)) : crop.x;
    const size_t span_bytes = static_cast<size_t>(crop.w) * 3u;
    std::vector<uint8_t> line_buf(span_bytes);      // ~9.8 KB at 8MP -> stays hot in L1d cache!
    std::vector<uint32_t> row_acc(static_cast<size_t>(gw) * 3u);
    const bool exact_4x4 = (crop.w == gw * 4u && crop.h == gh * 4u);

    std::vector<uint32_t> x_starts, x_ends;
    if (!exact_4x4) {
        x_starts.resize(gw);
        x_ends.resize(gw);
        for (uint32_t gx = 0; gx < gw; ++gx) {
            const uint32_t a = static_cast<uint32_t>(static_cast<uint64_t>(gx) * crop.w / gw);
            const uint32_t b = std::min(crop.w, std::max(a + 1u, static_cast<uint32_t>(static_cast<uint64_t>(gx + 1u) * crop.w / gw)));
            x_starts[gx] = a;
            x_ends[gx] = b;
        }
    }

    for (uint32_t gy = first; gy < last; ++gy) {
        const uint32_t cy0 = exact_4x4
                                 ? (crop.y + gy * 4u)
                                 : (crop.y + static_cast<uint32_t>(static_cast<uint64_t>(gy) * crop.h / gh));
        const uint32_t cy1 = exact_4x4
                                 ? (cy0 + 4u)
                                 : std::min(crop.y + crop.h,
                                            std::max(cy0 + 1u, crop.y + static_cast<uint32_t>(static_cast<uint64_t>(gy + 1u) * crop.h / gh)));
        std::fill(row_acc.begin(), row_acc.end(), 0u);
        const uint32_t rows_in_band = cy1 - cy0;

        for (uint32_t cy = cy0; cy < cy1; ++cy) {
            const uint32_t sy = rotate_180 ? (h - 1u - cy) : cy;
            const uint8_t *srow = src + static_cast<size_t>(sy) * stride + static_cast<size_t>(phys_x0) * 3u;
            std::memcpy(line_buf.data(), srow, span_bytes);

            if (exact_4x4) {
                uint32_t *acc = row_acc.data();
                if (!rotate_180) {
                    const uint8_t *p = line_buf.data();
                    for (uint32_t gx = 0; gx < gw; ++gx) {
                        acc[0] += static_cast<uint32_t>(p[0]) + p[3] + p[6] + p[9];
                        acc[1] += static_cast<uint32_t>(p[1]) + p[4] + p[7] + p[10];
                        acc[2] += static_cast<uint32_t>(p[2]) + p[5] + p[8] + p[11];
                        p += 12;
                        acc += 3;
                    }
                } else {
                    const uint8_t *lb = line_buf.data();
                    for (uint32_t gx = 0; gx < gw; ++gx) {
                        const uint8_t *p = lb + static_cast<size_t>(gw - 1u - gx) * 12u;
                        acc[0] += static_cast<uint32_t>(p[0]) + p[3] + p[6] + p[9];
                        acc[1] += static_cast<uint32_t>(p[1]) + p[4] + p[7] + p[10];
                        acc[2] += static_cast<uint32_t>(p[2]) + p[5] + p[8] + p[11];
                        acc += 3;
                    }
                }
            } else {
                const uint8_t *lb = line_buf.data();
                uint32_t *acc = row_acc.data();
                for (uint32_t gx = 0; gx < gw; ++gx) {
                    const uint32_t a = x_starts[gx];
                    const uint32_t b = x_ends[gx];
                    uint32_t s0 = 0, s1 = 0, s2 = 0;
                    if (!rotate_180) {
                        const uint8_t *p = lb + static_cast<size_t>(a) * 3u;
                        for (uint32_t lx = a; lx < b; ++lx) {
                            s0 += p[0];
                            s1 += p[1];
                            s2 += p[2];
                            p += 3;
                        }
                    } else {
                        for (uint32_t lx = a; lx < b; ++lx) {
                            const uint8_t *p = lb + static_cast<size_t>(crop.w - 1u - lx) * 3u;
                            s0 += p[0];
                            s1 += p[1];
                            s2 += p[2];
                        }
                    }
                    acc[0] += s0;
                    acc[1] += s1;
                    acc[2] += s2;
                    acc += 3;
                }
            }
        }

        uint8_t *drow = dst.pixels.data() + static_cast<size_t>(gy) * gw * 3u;
        const uint32_t *acc = row_acc.data();
        if (exact_4x4) {
            for (uint32_t gx = 0; gx < gw; ++gx) {
                const uint8_t c0 = static_cast<uint8_t>((acc[0] + 8u) >> 4);
                const uint8_t c1 = static_cast<uint8_t>((acc[1] + 8u) >> 4);
                const uint8_t c2 = static_cast<uint8_t>((acc[2] + 8u) >> 4);
                if (swap_rb) {
                    drow[0] = c2;
                    drow[1] = c1;
                    drow[2] = c0;
                } else {
                    drow[0] = c0;
                    drow[1] = c1;
                    drow[2] = c2;
                }
                acc += 3;
                drow += 3;
            }
        } else {
            for (uint32_t gx = 0; gx < gw; ++gx) {
                const uint32_t cnt = rows_in_band * (x_ends[gx] - x_starts[gx]);
                const uint32_t half = cnt / 2u;
                const uint8_t c0 = static_cast<uint8_t>((acc[0] + half) / cnt);
                const uint8_t c1 = static_cast<uint8_t>((acc[1] + half) / cnt);
                const uint8_t c2 = static_cast<uint8_t>((acc[2] + half) / cnt);
                if (swap_rb) {
                    drow[0] = c2;
                    drow[1] = c1;
                    drow[2] = c0;
                } else {
                    drow[0] = c0;
                    drow[1] = c1;
                    drow[2] = c2;
                }
                acc += 3;
                drow += 3;
            }
        }
    }
}

int32_t map_wb_mode_to_libcamera(int wb_mode) noexcept {
    switch (wb_mode) {
        case 1: return controls::AwbModeDaylight;
        case 2: return controls::AwbModeCloudy;
        case 3: return controls::AwbModeTungsten;
        case 4: return controls::AwbModeFluorescent;
        case 5: return controls::AwbModeIndoor;
        default: return controls::AwbModeAuto;
    }
}

}  // namespace

struct CameraEngine::Impl {
    CameraManager manager;
    std::shared_ptr<Camera> cam;
    std::unique_ptr<CameraConfiguration> cfg;
    std::unique_ptr<FrameBufferAllocator> alloc;
    std::vector<std::unique_ptr<Request>> requests;
    std::unordered_map<FrameBuffer *, std::vector<std::unique_ptr<MmapRegion>>> maps;
    Stream *stream = nullptr;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<Request *> completed;
    bool accepting = false;
    bool started = false;
    bool connected = false;
    bool acquired = false;
    bool manager_started = false;

    uint32_t active_w = 0;
    uint32_t active_h = 0;
    uint32_t active_stride = 0;
    bool active_is_bgr = false;
    bool active_sw_rot180 = false;
    bool has_scaler_crop = false;
    bool has_ev_ctrl = false;
    bool has_awb_mode_ctrl = false;
    bool has_ae_enable = false;
    bool has_exp_time_mode = false;
    bool has_ana_gain_mode = false;
    bool has_awb_enable = false;
    bool has_exp_time = false;
    bool has_ana_gain = false;
    bool has_colour_gains = false;

    uint32_t preview_w = kPreviewFull43W;
    uint32_t preview_h = kPreviewH;
    bool full43_preview = true;
    int rotation = 180;
    double zoom = 1.0;
    double ev = 0.0;
    int wb_mode = 0;
    int zoom_apply_left = 0;
    int ctrl_apply_left = 0;

    void probe_controls() {
        const auto &cm = cam->controls();
        has_scaler_crop = (cm.find(controls::ScalerCrop.id()) != cm.end());
        has_ev_ctrl = (cm.find(controls::ExposureValue.id()) != cm.end());
        has_awb_mode_ctrl = (cm.find(controls::AwbMode.id()) != cm.end());
        has_ae_enable = (cm.find(controls::AeEnable.id()) != cm.end());
        has_exp_time_mode = (cm.find(controls::ExposureTimeMode.id()) != cm.end());
        has_ana_gain_mode = (cm.find(controls::AnalogueGainMode.id()) != cm.end());
        has_awb_enable = (cm.find(controls::AwbEnable.id()) != cm.end());
        has_exp_time = (cm.find(controls::ExposureTime.id()) != cm.end());
        has_ana_gain = (cm.find(controls::AnalogueGain.id()) != cm.end());
        has_colour_gains = (cm.find(controls::ColourGains.id()) != cm.end());
    }

    void apply_isp_auto_controls(ControlList &ctrls) const {
        if (has_exp_time_mode) ctrls.set(controls::ExposureTimeMode, controls::ExposureTimeModeAuto);
        if (has_ana_gain_mode) ctrls.set(controls::AnalogueGainMode, controls::AnalogueGainModeAuto);
        if (has_ae_enable) ctrls.set(controls::AeEnable, true);
        if (has_ev_ctrl) ctrls.set(controls::ExposureValue, static_cast<float>(ev));
        if (has_awb_enable) ctrls.set(controls::AwbEnable, true);
        if (has_awb_mode_ctrl) ctrls.set(controls::AwbMode, map_wb_mode_to_libcamera(wb_mode));
    }

    std::optional<std::string> orig_config_env;
    std::optional<std::string> orig_tuning_env;
    bool modified_config_env = false;
    bool modified_tuning_env = false;

    void on_request_completed(Request *req) {
        std::lock_guard<std::mutex> lock(mu);
        if (accepting && req->status() == Request::RequestComplete) {
            completed.push_back(req);
            cv.notify_one();
        }
    }

    void stop_stream_only() noexcept {
        {
            std::lock_guard<std::mutex> lock(mu);
            accepting = false;
        }
        if (started && cam) {
            cam->stop();
            started = false;
        }
        if (connected && cam) {
            cam->requestCompleted.disconnect(this, &Impl::on_request_completed);
            connected = false;
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            completed.clear();
        }
        requests.clear();
        maps.clear();
        alloc.reset();
        cfg.reset();
        stream = nullptr;
    }

    void restore_env() noexcept {
        if (modified_config_env) {
            if (orig_config_env) ::setenv("LIBCAMERA_RPI_CONFIG_FILE", orig_config_env->c_str(), 1);
            else ::unsetenv("LIBCAMERA_RPI_CONFIG_FILE");
            modified_config_env = false;
        }
        if (modified_tuning_env) {
            if (orig_tuning_env) ::setenv("LIBCAMERA_RPI_TUNING_FILE", orig_tuning_env->c_str(), 1);
            else ::unsetenv("LIBCAMERA_RPI_TUNING_FILE");
            modified_tuning_env = false;
        }
    }

    void shutdown_all() noexcept {
        stop_stream_only();
        if (acquired && cam) {
            cam->release();
            acquired = false;
        }
        cam.reset();
        if (manager_started) {
            manager.stop();
            manager_started = false;
        }
        restore_env();
    }

    void configure_and_start_preview(CameraInitInfo *init_out = nullptr) {
        stop_stream_only();

        const std::array roles{StreamRole::Viewfinder};
        cfg = cam->generateConfiguration(roles);
        if (!cfg || cfg->empty()) {
            throw std::runtime_error("no viewfinder configuration");
        }
        auto &s = cfg->at(0);
        s.size = Size{full43_preview ? kPreviewFull43W : kPreviewW, kPreviewH};
        s.pixelFormat = formats::BGR888;  // RGB byte order in memory on RPi VC4
        s.bufferCount = 3;

        cfg->sensorConfig = SensorConfiguration{};
        cfg->sensorConfig->outputSize = Size{kPreviewSensorW, kPreviewSensorH};
        cfg->sensorConfig->bitDepth = 10;
        cfg->orientation = (rotation == 180) ? Orientation::Rotate180 : Orientation::Rotate0;

        if (cfg->validate() == CameraConfiguration::Invalid) {
            throw std::runtime_error("invalid preview camera configuration");
        }
        if (s.pixelFormat != formats::BGR888 && s.pixelFormat != formats::RGB888) {
            throw std::runtime_error("unsupported adjusted preview format: " + s.pixelFormat.toString());
        }

        require_lc(cam->configure(cfg.get()), "camera.configure(preview)");
        active_w = s.size.width;
        active_h = s.size.height;
        preview_w = active_w;
        preview_h = active_h;
        active_stride = s.stride;
        // On RPi VC4: BGR888 = R,G,B bytes; RGB888 = B,G,R bytes.
        active_is_bgr = (s.pixelFormat == formats::RGB888);
        active_sw_rot180 = (rotation == 180 && cfg->orientation != Orientation::Rotate180);
        stream = s.stream();

        alloc = std::make_unique<FrameBufferAllocator>(cam);
        require_lc(alloc->allocate(stream), "allocate(preview)");
        const auto &buffers = alloc->buffers(stream);
        if (buffers.empty()) {
            throw std::runtime_error("no allocated preview buffers");
        }

        completed.reserve(buffers.size());
        for (const auto &buf : buffers) {
            auto &mapped = maps[buf.get()];
            for (const auto &p : buf->planes()) {
                mapped.push_back(std::make_unique<MmapRegion>(p.fd.get(), p.offset, p.length, PROT_READ));
            }
            auto req = cam->createRequest();
            if (!req) throw std::runtime_error("createRequest(preview) failed");
            require_lc(req->addBuffer(stream, buf.get()), "addBuffer(preview)");
            requests.push_back(std::move(req));
        }

        cam->requestCompleted.connect(this, &Impl::on_request_completed);
        connected = true;

        ControlList startup_controls(cam->controls());
        probe_controls();
        if (has_scaler_crop) {
            // AGENTS.md §3.2: preview ScalerCrop is always in full 3280x2464 pixel-array coords.
            // AGENTS.md §3.3: do NOT clamp FrameDurationLimits on preview (preserves low-light AE).
            CropRect crop = preview_scaler_crop(active_w, active_h, zoom);
            startup_controls.set(controls::ScalerCrop, Rectangle(crop.x, crop.y, crop.w, crop.h));
        }
        apply_isp_auto_controls(startup_controls);
        zoom_apply_left = 0;
        ctrl_apply_left = 0;

        {
            std::lock_guard<std::mutex> lock(mu);
            accepting = true;
        }
        require_lc(cam->start(&startup_controls), "camera.start(preview)");
        started = true;
        for (auto &req : requests) {
            require_lc(cam->queueRequest(req.get()), "queueRequest(preview)");
        }

        if (init_out) {
            init_out->preview_format = s.pixelFormat.toString();
            init_out->preview_w = active_w;
            init_out->preview_h = active_h;
            init_out->preview_stride = active_stride;
            init_out->preview_buffers = static_cast<uint32_t>(buffers.size());
            init_out->hw_rotate180 = (rotation == 180 && !active_sw_rot180);
        }
    }

    void read_request_rgb(Request *req, bool swap_rb, bool rot180, std::vector<uint8_t> &dst) {
        auto *buf = req->findBuffer(stream);
        if (!buf) throw std::runtime_error("completed request has no buffer");
        const auto &planes = maps.at(buf);
        if (planes.empty()) throw std::runtime_error("mapped buffer has no planes");
        int fd = planes[0]->fd;
        dma_sync_fd(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        try {
            copy_packed_rgb(planes[0]->data(), planes[0]->length, active_w, active_h,
                            active_stride, swap_rb, rot180, dst);
        } catch (...) {
            dma_buf_sync end_s{DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
            while (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &end_s) < 0 && errno == EINTR) {}
            throw;
        }
        dma_sync_fd(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }

    void read_request_rgb_downsampled_crop(Request *req,
                                           bool swap_rb,
                                           bool rot180,
                                           CropRect crop,
                                           RgbImage &dst) {
        auto *buf = req->findBuffer(stream);
        if (!buf) throw std::runtime_error("completed HDR bracket request has no buffer");
        const auto &planes = maps.at(buf);
        if (planes.empty()) throw std::runtime_error("mapped HDR bracket buffer has no planes");
        int fd = planes[0]->fd;
        dma_sync_fd(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        try {
            copy_downsampled_rgb_crop(planes[0]->data(), planes[0]->length, active_w, active_h,
                                      active_stride, swap_rb, rot180, crop, dst);
        } catch (...) {
            dma_buf_sync end_s{DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
            while (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &end_s) < 0 && errno == EINTR) {}
            throw;
        }
        dma_sync_fd(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }

    void configure_and_start_still(uint32_t capture_w,
                                   uint32_t capture_h,
                                   uint32_t sensor_w,
                                   uint32_t sensor_h) {
        stop_stream_only();

        const std::array roles{StreamRole::StillCapture};
        cfg = cam->generateConfiguration(roles);
        if (!cfg || cfg->empty()) {
            throw std::runtime_error("no still configuration");
        }
        auto &s = cfg->at(0);
        s.size = Size{capture_w, capture_h};
        s.pixelFormat = formats::BGR888;  // 24.2 MB CMA at 8MP (vs 32.3 MB for XBGR8888)
        s.bufferCount = 1;

        cfg->sensorConfig = SensorConfiguration{};
        cfg->sensorConfig->outputSize = Size{sensor_w, sensor_h};
        cfg->sensorConfig->bitDepth = 10;
        cfg->orientation = (rotation == 180) ? Orientation::Rotate180 : Orientation::Rotate0;

        if (cfg->validate() == CameraConfiguration::Invalid) {
            throw std::runtime_error("invalid still camera configuration");
        }
        if (s.pixelFormat != formats::BGR888 && s.pixelFormat != formats::RGB888) {
            throw std::runtime_error("unsupported adjusted still format: " + s.pixelFormat.toString());
        }

        require_lc(cam->configure(cfg.get()), "camera.configure(still)");
        active_w = s.size.width;
        active_h = s.size.height;
        active_stride = s.stride;
        active_is_bgr = (s.pixelFormat == formats::RGB888);
        active_sw_rot180 = (rotation == 180 && cfg->orientation != Orientation::Rotate180);
        stream = s.stream();

        alloc = std::make_unique<FrameBufferAllocator>(cam);
        int alloc_rc = alloc->allocate(stream);
        if (alloc_rc < 0) {
            throw std::system_error(-alloc_rc, std::generic_category(), "allocate(still)");
        }
        const auto &buffers = alloc->buffers(stream);
        if (buffers.empty()) {
            throw std::runtime_error("no allocated still buffers");
        }

        for (const auto &buf : buffers) {
            auto &mapped = maps[buf.get()];
            for (const auto &p : buf->planes()) {
                mapped.push_back(std::make_unique<MmapRegion>(p.fd.get(), p.offset, p.length, PROT_READ));
            }
            auto req = cam->createRequest();
            if (!req) throw std::runtime_error("createRequest(still) failed");
            require_lc(req->addBuffer(stream, buf.get()), "addBuffer(still)");
            requests.push_back(std::move(req));
        }

        cam->requestCompleted.connect(this, &Impl::on_request_completed);
        connected = true;

        ControlList startup_controls(cam->controls());
        if (has_scaler_crop) {
            // AGENTS.md §3.1: still capture always requests full sensor frame; zoom/aspect is cropped in software.
            startup_controls.set(controls::ScalerCrop, Rectangle(0, 0, kSensorW, kSensorH));
        }
        apply_isp_auto_controls(startup_controls);
        {
            std::lock_guard<std::mutex> lock(mu);
            accepting = true;
        }
        require_lc(cam->start(&startup_controls), "camera.start(still)");
        started = true;
        for (auto &req : requests) {
            require_lc(cam->queueRequest(req.get()), "queueRequest(still)");
        }
    }

    void configure_and_start_video(uint32_t target_w, uint32_t target_h) {
        stop_stream_only();

        const std::array roles{StreamRole::VideoRecording};
        cfg = cam->generateConfiguration(roles);
        if (!cfg || cfg->empty()) {
            throw std::runtime_error("no video configuration");
        }
        auto &s = cfg->at(0);
        s.size = Size{target_w, target_h};
        s.pixelFormat = formats::YUV420;
        s.bufferCount = 3;

        cfg->sensorConfig = SensorConfiguration{};
        cfg->sensorConfig->outputSize = Size{kPreviewSensorW, kPreviewSensorH};
        cfg->sensorConfig->bitDepth = 10;
        cfg->orientation = (rotation == 180) ? Orientation::Rotate180 : Orientation::Rotate0;

        if (cfg->validate() == CameraConfiguration::Invalid) {
            throw std::runtime_error("invalid video camera configuration");
        }
        if (s.pixelFormat != formats::YUV420) {
            throw std::runtime_error("unsupported adjusted video format: " + s.pixelFormat.toString());
        }

        require_lc(cam->configure(cfg.get()), "camera.configure(video)");
        active_w = s.size.width;
        active_h = s.size.height;
        active_stride = s.stride;
        active_is_bgr = false;
        active_sw_rot180 = (rotation == 180 && cfg->orientation != Orientation::Rotate180);
        stream = s.stream();

        alloc = std::make_unique<FrameBufferAllocator>(cam);
        require_lc(alloc->allocate(stream), "allocate(video)");
        const auto &buffers = alloc->buffers(stream);
        if (buffers.empty()) {
            throw std::runtime_error("no allocated video buffers");
        }

        completed.reserve(buffers.size());
        for (const auto &buf : buffers) {
            auto &mapped = maps[buf.get()];
            for (const auto &p : buf->planes()) {
                mapped.push_back(std::make_unique<MmapRegion>(p.fd.get(), p.offset, p.length, PROT_READ));
            }
            auto req = cam->createRequest();
            if (!req) throw std::runtime_error("createRequest(video) failed");
            require_lc(req->addBuffer(stream, buf.get()), "addBuffer(video)");
            requests.push_back(std::move(req));
        }

        cam->requestCompleted.connect(this, &Impl::on_request_completed);
        connected = true;

        ControlList startup_controls(cam->controls());
        if (has_scaler_crop) {
            // AGENTS.md §3.2: video ScalerCrop is always in full 3280x2464 pixel-array coords
            // matched to the video stream's aspect ratio.
            CropRect crop = preview_scaler_crop(active_w, active_h, zoom);
            startup_controls.set(controls::ScalerCrop, Rectangle(crop.x, crop.y, crop.w, crop.h));
        }
        apply_isp_auto_controls(startup_controls);
        zoom_apply_left = 0;
        ctrl_apply_left = 0;

        {
            std::lock_guard<std::mutex> lock(mu);
            accepting = true;
        }
        require_lc(cam->start(&startup_controls), "camera.start(video)");
        started = true;
        for (auto &req : requests) {
            require_lc(cam->queueRequest(req.get()), "queueRequest(video)");
        }
    }

    void read_request_yuv420(Request *req, std::vector<uint8_t> &dst) {
        auto *buf = req->findBuffer(stream);
        if (!buf) throw std::runtime_error("completed video request has no buffer");
        const auto &planes = maps.at(buf);
        if (planes.empty()) throw std::runtime_error("mapped video buffer has no planes");

        std::vector<int> synced_fds;
        synced_fds.reserve(planes.size());
        auto sync_all = [&](uint64_t flags, bool ignore_err) {
            for (const auto &p : planes) {
                int fd = p->fd;
                if (std::find(synced_fds.begin(), synced_fds.end(), fd) != synced_fds.end()) continue;
                synced_fds.push_back(fd);
                if (ignore_err) {
                    dma_buf_sync s{flags};
                    while (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && errno == EINTR) {}
                } else {
                    dma_sync_fd(fd, flags);
                }
            }
        };

        sync_all(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ, false);
        try {
            copy_packed_yuv420(planes, active_w, active_h, active_stride, active_sw_rot180, dst);
        } catch (...) {
            synced_fds.clear();
            sync_all(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ, true);
            throw;
        }
        synced_fds.clear();
        sync_all(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ, false);
    }
};

CameraEngine::CameraEngine() : impl_(std::make_unique<Impl>()) {}
CameraEngine::~CameraEngine() { shutdown(); }

CameraInitInfo CameraEngine::start(const std::filesystem::path &exe_dir,
                                   int rotation,
                                   double zoom,
                                   bool full43_preview,
                                   double ev,
                                   int wb_mode) {
    impl_->rotation = (rotation == 0) ? 0 : 180;
    impl_->zoom = std::max(1.0, zoom);
    impl_->full43_preview = full43_preview;
    impl_->ev = std::clamp(ev, -2.0, 2.0);
    impl_->wb_mode = std::clamp(wb_mode, 0, static_cast<int>(kWbModeNames.size()) - 1);

    CameraInitInfo info;

    // 1. Apply bundled low-memory.yaml (min_unicam_buffers: 2) unless caller overrode env.
    if (const char *cur = std::getenv("LIBCAMERA_RPI_CONFIG_FILE"); cur && *cur) {
        info.config_file = cur;
    } else if (auto lowmem = resolve_low_memory_yaml(exe_dir)) {
        impl_->orig_config_env = std::nullopt;
        ::setenv("LIBCAMERA_RPI_CONFIG_FILE", lowmem->c_str(), 1);
        impl_->modified_config_env = true;
        info.config_file = lowmem->string();
    }

    // 2. Apply optional custom VC4 IMX219 tuning file with JSON validation fallback.
    if (auto tuning = resolve_tuning_file(exe_dir)) {
        if (const char *cur = std::getenv("LIBCAMERA_RPI_TUNING_FILE"); cur && *cur) {
            impl_->orig_tuning_env = cur;
        }
        ::setenv("LIBCAMERA_RPI_TUNING_FILE", tuning->c_str(), 1);
        impl_->modified_tuning_env = true;
        info.tuning_file = tuning->string();
    }

    const auto t_mgr = steady_clock::now();
    require_lc(impl_->manager.start(), "CameraManager.start");
    impl_->manager_started = true;
    info.manager_start_ms = elapsed_ms(t_mgr);

    if (impl_->manager.cameras().empty()) {
        throw std::runtime_error("no libcamera camera detected");
    }
    impl_->cam = impl_->manager.cameras()[0];
    info.camera_id = impl_->cam->id();
    require_lc(impl_->cam->acquire(), "camera.acquire");
    impl_->acquired = true;

    const auto t_prev = steady_clock::now();
    impl_->configure_and_start_preview(&info);
    info.preview_start_ms = elapsed_ms(t_prev);
    return info;
}

bool CameraEngine::poll_preview(PreviewFrame &out) {
    std::vector<Request *> batch;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        batch.swap(impl_->completed);
    }
    if (batch.empty()) {
        out.received = 0;
        out.dropped = 0;
        return false;
    }

    auto recycle = [&](Request *r) {
        r->reuse(Request::ReuseBuffers);
        if (impl_->has_scaler_crop && impl_->zoom_apply_left > 0) {
            CropRect c = preview_scaler_crop(impl_->active_w, impl_->active_h, impl_->zoom);
            r->controls().set(controls::ScalerCrop, Rectangle(c.x, c.y, c.w, c.h));
            --impl_->zoom_apply_left;
        }
        if (impl_->ctrl_apply_left > 0) {
            impl_->apply_isp_auto_controls(r->controls());
            --impl_->ctrl_apply_left;
        }
        require_lc(impl_->cam->queueRequest(r), "queueRequest(preview)");
    };

    for (size_t i = 0; i + 1 < batch.size(); ++i) {
        recycle(batch[i]);
    }
    Request *latest = batch.back();

    out.w = impl_->active_w;
    out.h = impl_->active_h;
    out.bgr = impl_->active_is_bgr;
    out.received = batch.size();
    out.dropped = batch.size() - 1;

    // Preview keeps native byte order (RGB for BGR888, BGR for RGB888) and lets Canvas handle swap if needed.
    impl_->read_request_rgb(latest, /*swap_rb=*/false, impl_->active_sw_rot180, out.pixels);
    recycle(latest);
    return true;
}

void CameraEngine::set_zoom(double zoom) {
    impl_->zoom = std::max(1.0, zoom);
    impl_->zoom_apply_left = 3;
}

void CameraEngine::set_exposure_wb(double ev, int wb_mode) {
    impl_->ev = std::clamp(ev, -2.0, 2.0);
    impl_->wb_mode = std::clamp(wb_mode, 0, static_cast<int>(kWbModeNames.size()) - 1);
    impl_->ctrl_apply_left = 3;
}

void CameraEngine::set_full43_preview(bool full43) {
    if (impl_->full43_preview == full43) return;
    impl_->full43_preview = full43;
    if (impl_->acquired && impl_->cam && impl_->started) {
        impl_->configure_and_start_preview();
    }
}

void CameraEngine::set_rotation(int rotation) {
    int norm = (rotation == 0) ? 0 : 180;
    if (norm == impl_->rotation) return;
    impl_->rotation = norm;
    if (impl_->acquired && impl_->cam) {
        impl_->configure_and_start_preview();
    }
}

StillCaptureResult CameraEngine::capture_still(uint32_t target_w,
                                               uint32_t target_h,
                                               double zoom,
                                               int ae_budget_ms,
                                               std::function<void(RgbImage &, const HdrBracketData &)> on_paused_image,
                                               bool capture_hdr_bracket) {
    const auto t_total = steady_clock::now();
    StillCaptureResult res;

    // 1. Pause preview stream without tearing down CameraManager/Camera.
    const auto t_stop = steady_clock::now();
    impl_->stop_stream_only();
    res.stop_preview_ms = elapsed_ms(t_stop);

    // Full 8MP sensor for 8MP & 1080P; smaller sensor mode only if user explicitly picked 2MP/VGA.
    const bool use_full_sensor = (target_w > kPreviewSensorW || target_h > kPreviewSensorH);
    const uint32_t capture_w = use_full_sensor ? kSensorW : target_w;
    const uint32_t capture_h = use_full_sensor ? kSensorH : target_h;
    const uint32_t sensor_w = use_full_sensor ? kSensorW : kPreviewSensorW;
    const uint32_t sensor_h = use_full_sensor ? kSensorH : kPreviewSensorH;

    // 2. Configure & start still stream (retry once on ENOMEM; NEVER silent downgrade to 2MP).
    const auto t_cfg = steady_clock::now();
    for (int attempt = 1; attempt <= 2; ++attempt) {
        try {
            impl_->configure_and_start_still(capture_w, capture_h, sensor_w, sensor_h);
            break;
        } catch (const std::system_error &e) {
            const bool oom = is_enomem_error(-e.code().value()) || (e.code().value() == ENOMEM);
            log_event("CAPTURE", "still config failed attempt=" + std::to_string(attempt) +
                                     " " + std::to_string(capture_w) + "x" + std::to_string(capture_h) +
                                     " err=" + e.what() + " | " + mem_snapshot());
            impl_->stop_stream_only();
            if (oom && attempt == 1) {
                std::this_thread::sleep_for(milliseconds(300));
                continue;
            }
            // Restore 25fps preview before propagating loud error.
            try {
                impl_->configure_and_start_preview();
            } catch (...) {
            }
            throw std::runtime_error(oom ? "LOW CMA (8MP ENOMEM) - RETRY" : e.what());
        } catch (...) {
            impl_->stop_stream_only();
            try {
                impl_->configure_and_start_preview();
            } catch (...) {
            }
            throw;
        }
    }
    res.config_still_ms = elapsed_ms(t_cfg);

    // 3. Bounded AE settle loop (<= ae_budget_ms from still start, stopping early on convergence).
    const auto t_ae = steady_clock::now();
    Request *final_req = nullptr;
    int32_t prev_exp = -1;
    float prev_gain = -1.0f;
    int frames_seen = 0;

    auto wait_next_frame = [&](milliseconds timeout) -> Request * {
        std::unique_lock<std::mutex> lock(impl_->mu);
        bool ok = impl_->cv.wait_for(lock, timeout, [&]() { return !impl_->completed.empty(); });
        if (!ok || impl_->completed.empty()) return nullptr;
        Request *r = impl_->completed.back();
        impl_->completed.clear();
        return r;
    };

    try {
        while (true) {
            Request *r = wait_next_frame(frames_seen == 0 ? milliseconds(3000) : milliseconds(1500));
            if (!r) {
                throw std::runtime_error("still capture frame timeout");
            }
            ++frames_seen;
            int32_t cur_exp = -1;
            float cur_gain = -1.0f;
            if (auto e = r->metadata().get(controls::ExposureTime)) cur_exp = *e;
            if (auto g = r->metadata().get(controls::AnalogueGain)) cur_gain = *g;

            res.ae_frames = frames_seen;
            if (cur_exp > 0) res.exposure_us = cur_exp;
            if (cur_gain > 0.0f) res.analogue_gain = cur_gain;

            const double ae_ms_now = elapsed_ms(t_ae);
            bool converged = false;
            if (frames_seen >= 2 && prev_exp > 0 && cur_exp > 0 && prev_gain > 0.0f && cur_gain > 0.0f) {
                double d_exp = std::abs(static_cast<double>(cur_exp - prev_exp)) / static_cast<double>(prev_exp);
                double d_gain = std::abs(static_cast<double>(cur_gain - prev_gain)) / static_cast<double>(prev_gain);
                converged = (d_exp < 0.05 && d_gain < 0.05);
            }

            if (ae_budget_ms <= 0 || converged || frames_seen >= 3 ||
                (frames_seen >= 2 && ae_ms_now >= static_cast<double>(ae_budget_ms))) {
                final_req = r;
                break;
            }

            prev_exp = cur_exp;
            prev_gain = cur_gain;
            r->reuse(Request::ReuseBuffers);
            if (impl_->has_scaler_crop) {
                r->controls().set(controls::ScalerCrop, Rectangle(0, 0, kSensorW, kSensorH));
            }
            impl_->apply_isp_auto_controls(r->controls());
            require_lc(impl_->cam->queueRequest(r), "queueRequest(still-ae)");
        }
        res.ae_wait_ms = elapsed_ms(t_ae);

        // Snapshot 0 EV metadata (including ColourGains) before reusing request for HDR bracket
        res.hdr_bracket.ev0_exposure_us = res.exposure_us;
        res.hdr_bracket.ev0_analogue_gain = res.analogue_gain;
        if (auto dg0 = final_req->metadata().get(controls::DigitalGain)) {
            res.hdr_bracket.ev0_digital_gain = *dg0;
        }
        if (auto ct0 = final_req->metadata().get(controls::ColourTemperature)) {
            res.hdr_bracket.ev0_colour_temp = *ct0;
        }
        if (auto lx0 = final_req->metadata().get(controls::Lux)) {
            res.hdr_bracket.ev0_lux = *lx0;
        }
        std::array<float, 2> locked_cg{0.0f, 0.0f};
        bool has_locked_cg = false;
        if (auto cg = final_req->metadata().get(controls::ColourGains)) {
            if (cg->size() >= 2u && (*cg)[0] > 0.0f && (*cg)[1] > 0.0f) {
                locked_cg[0] = (*cg)[0];
                locked_cg[1] = (*cg)[1];
                res.hdr_bracket.ev0_colour_gains[0] = locked_cg[0];
                res.hdr_bracket.ev0_colour_gains[1] = locked_cg[1];
                has_locked_cg = true;
            }
        }

        // 4. Copy RGB888 out of DMA-BUF (stripping row stride padding).
        const auto t_copy = steady_clock::now();
        RgbImage raw;
        raw.w = impl_->active_w;
        raw.h = impl_->active_h;
        res.raw_w = raw.w;
        res.raw_h = raw.h;
        impl_->read_request_rgb(final_req, impl_->active_is_bgr, impl_->active_sw_rot180, raw.pixels);
        res.copy_ms = elapsed_ms(t_copy);

        // 4b. Optional real 2-frame physical IMX219 -2.0 EV dark highlight bracket for ISO 21496-1 Ultra HDR.
        // Reuses the ALREADY-ALLOCATED single still buffer & downsamples directly from DMA-BUF to ~820x616
        // (~1.5 MB RAM, zero second 24 MB allocation!).
        if (capture_hdr_bracket && (impl_->has_exp_time_mode || impl_->has_ae_enable) &&
            impl_->has_exp_time && impl_->has_ana_gain &&
            res.exposure_us >= 250 && res.analogue_gain > 0.0f) {
            const auto t_hdr = steady_clock::now();
            const double ev0_prod = static_cast<double>(res.exposure_us) * static_cast<double>(res.analogue_gain);
            int32_t dark_exp = std::max<int32_t>(100, res.exposure_us / 4);
            float dark_gain = res.analogue_gain;
            if (res.exposure_us < 400 && dark_gain > 1.25f) {
                const double desired = ev0_prod * 0.25;
                dark_gain = static_cast<float>(std::clamp(desired / static_cast<double>(dark_exp),
                                                          1.0, static_cast<double>(res.analogue_gain)));
            }

            // Compute exact crop matching crop_still_rgb() so dark_small aligns 1:1 with res.image!
            const double eff_zoom = std::max(1.0, zoom);
            const double target_aspect = static_cast<double>(target_w) / static_cast<double>(target_h);
            const double sensor_aspect = static_cast<double>(raw.w) / static_cast<double>(raw.h);
            CropRect hdr_crop{0u, 0u, raw.w, raw.h};
            if (!(eff_zoom <= 1.0001 && std::abs(target_aspect - sensor_aspect) < 1e-3 &&
                  raw.w <= target_w && raw.h <= target_h)) {
                hdr_crop = rect_in(raw.w, raw.h, target_aspect, 1.0 / eff_zoom);
            }

            try {
                Request *cur_r = final_req;
                for (int bf = 1; bf <= 5; ++bf) {
                    cur_r->reuse(Request::ReuseBuffers);
                    if (impl_->has_scaler_crop) {
                        cur_r->controls().set(controls::ScalerCrop, Rectangle(0, 0, kSensorW, kSensorH));
                    }
                    if (impl_->has_exp_time_mode) {
                        cur_r->controls().set(controls::ExposureTimeMode, controls::ExposureTimeModeManual);
                    }
                    if (impl_->has_ana_gain_mode) {
                        cur_r->controls().set(controls::AnalogueGainMode, controls::AnalogueGainModeManual);
                    }
                    if (impl_->has_ae_enable) {
                        cur_r->controls().set(controls::AeEnable, false);
                    }
                    cur_r->controls().set(controls::ExposureTime, dark_exp);
                    cur_r->controls().set(controls::AnalogueGain, dark_gain);
                    if (has_locked_cg && impl_->has_awb_enable && impl_->has_colour_gains) {
                        cur_r->controls().set(controls::AwbEnable, false);
                        cur_r->controls().set(controls::ColourGains,
                                              std::span<const float, 2>(locked_cg.data(), 2));
                    }
                    require_lc(impl_->cam->queueRequest(cur_r), "queueRequest(still-hdr-dark)");
                    Request *done = wait_next_frame(milliseconds(1200));
                    if (!done) break;
                    cur_r = done;
                    res.hdr_bracket.bracket_frames = bf;

                    int32_t de = -1;
                    float dg = -1.0f;
                    if (auto e = done->metadata().get(controls::ExposureTime)) de = *e;
                    if (auto g = done->metadata().get(controls::AnalogueGain)) dg = *g;
                    if (de > 0 && dg > 0.0f) {
                        const double ratio = ev0_prod / (static_cast<double>(de) * static_cast<double>(dg));
                        if (ratio >= 2.1 || bf == 5) {
                            if (ratio >= 1.5) {
                                impl_->read_request_rgb_downsampled_crop(
                                    done, impl_->active_is_bgr, impl_->active_sw_rot180,
                                    hdr_crop, res.hdr_bracket.dark_small);
                                res.hdr_bracket.actual_stops = std::log2(ratio);
                                res.hdr_bracket.dark_exposure_us = de;
                                res.hdr_bracket.dark_analogue_gain = dg;
                                float ddg = 0.0f;
                                if (auto g_dig = done->metadata().get(controls::DigitalGain)) ddg = *g_dig;
                                res.hdr_bracket.dark_digital_gain = ddg;
                                if (auto cg = done->metadata().get(controls::ColourGains); cg && cg->size() >= 2u) {
                                    res.hdr_bracket.dark_colour_gains[0] = (*cg)[0];
                                    res.hdr_bracket.dark_colour_gains[1] = (*cg)[1];
                                }
                                if (auto ct = done->metadata().get(controls::ColourTemperature)) {
                                    res.hdr_bracket.dark_colour_temp = *ct;
                                }
                                if (auto lx = done->metadata().get(controls::Lux)) {
                                    res.hdr_bracket.dark_lux = *lx;
                                }
                                const double eff_dg0 = (res.hdr_bracket.ev0_digital_gain > 0.0f)
                                                           ? static_cast<double>(res.hdr_bracket.ev0_digital_gain)
                                                           : 1.0;
                                const double eff_dgd = (ddg > 0.0f) ? static_cast<double>(ddg) : 1.0;
                                const double total_ratio =
                                    (ev0_prod * eff_dg0) / (static_cast<double>(de) * static_cast<double>(dg) * eff_dgd);
                                if (total_ratio > 0.0) {
                                    res.hdr_bracket.actual_stops_total = std::log2(total_ratio);
                                }
                            }
                            break;
                        }
                    }
                }
            } catch (const std::exception &e) {
                // Never let optional HDR bracket break normal 8MP photo capture!
                log_event("HDR", std::string("dark bracket skipped: ") + e.what());
                res.hdr_bracket.dark_small = {};
                res.hdr_bracket.actual_stops = 0.0;
            }
            res.hdr_bracket.bracket_ms = elapsed_ms(t_hdr);
        }

        // 5. Immediately stop still stream & free the 24.2 MB 8MP CMA DMA-BUF BEFORE cropping/encoding!
        impl_->stop_stream_only();

        // 6. Deterministic software crop for zoom and non-4:3 aspect (e.g., 1080P).
        res.image = crop_still_rgb(std::move(raw), target_w, target_h, zoom);

        // 7. Run optional paused work (LUT + Ultra HDR gain map + turbojpeg encode) with 8MP CMA already freed.
        if (on_paused_image) {
            on_paused_image(res.image, res.hdr_bracket);
        }
    } catch (...) {
        impl_->stop_stream_only();
        try {
            impl_->configure_and_start_preview();
        } catch (...) {
        }
        throw;
    }

    // 8. Resume 25fps preview (~41 ms).
    const auto t_resume = steady_clock::now();
    impl_->configure_and_start_preview();
    res.resume_preview_ms = elapsed_ms(t_resume);
    res.total_ms = elapsed_ms(t_total);
    return res;
}

void CameraEngine::pause_preview() noexcept {
    if (impl_) impl_->stop_stream_only();
}

void CameraEngine::resume_preview() {
    if (impl_ && impl_->acquired && impl_->cam) {
        impl_->configure_and_start_preview();
    }
}

void CameraEngine::start_video(uint32_t target_w,
                               uint32_t target_h,
                               double zoom,
                               uint32_t *actual_w,
                               uint32_t *actual_h) {
    impl_->zoom = std::max(1.0, zoom);
    try {
        impl_->configure_and_start_video(target_w, target_h);
    } catch (...) {
        impl_->stop_stream_only();
        try {
            impl_->configure_and_start_preview();
        } catch (...) {
        }
        throw;
    }
    if (actual_w) *actual_w = impl_->active_w;
    if (actual_h) *actual_h = impl_->active_h;
}

bool CameraEngine::poll_video_yuv(VideoFrame &out) {
    std::vector<Request *> batch;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        batch.swap(impl_->completed);
    }
    if (batch.empty()) {
        out.received = 0;
        out.dropped = 0;
        return false;
    }

    auto recycle = [&](Request *r) {
        r->reuse(Request::ReuseBuffers);
        if (impl_->has_scaler_crop && impl_->zoom_apply_left > 0) {
            CropRect c = preview_scaler_crop(impl_->active_w, impl_->active_h, impl_->zoom);
            r->controls().set(controls::ScalerCrop, Rectangle(c.x, c.y, c.w, c.h));
            --impl_->zoom_apply_left;
        }
        if (impl_->ctrl_apply_left > 0) {
            impl_->apply_isp_auto_controls(r->controls());
            --impl_->ctrl_apply_left;
        }
        require_lc(impl_->cam->queueRequest(r), "queueRequest(video)");
    };

    for (size_t i = 0; i + 1 < batch.size(); ++i) {
        recycle(batch[i]);
    }
    Request *latest = batch.back();

    out.w = impl_->active_w;
    out.h = impl_->active_h;
    out.received = batch.size();
    out.dropped = batch.size() - 1;

    impl_->read_request_yuv420(latest, out.yuv420);
    recycle(latest);
    return true;
}

void CameraEngine::stop_video_and_resume_preview() {
    if (!impl_) return;
    impl_->stop_stream_only();
    if (impl_->acquired && impl_->cam) {
        impl_->configure_and_start_preview();
    }
}

void CameraEngine::shutdown() noexcept {
    if (impl_) impl_->shutdown_all();
}

uint32_t CameraEngine::preview_w() const noexcept { return impl_ ? impl_->preview_w : kPreviewW; }
uint32_t CameraEngine::preview_h() const noexcept { return impl_ ? impl_->preview_h : kPreviewH; }

}  // namespace fb
