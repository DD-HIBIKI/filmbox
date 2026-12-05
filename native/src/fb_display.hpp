#pragma once
// FilmBox Native — RAII /dev/fb0 RGB565 framebuffer & Linux evdev keyboard discovery.
// Adapted from CyberCam v0.8.1 (MIT).

#include "fb_canvas.hpp"
#include "fb_os.hpp"

#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace fb {

class Display {
public:
    explicit Display(const std::string &path = "/dev/fb0")
        : fd_(::open(path.c_str(), O_RDWR | O_CLOEXEC)) {
        if (!fd_ ||
            ::ioctl(fd_.n, FBIOGET_VSCREENINFO, &v_) < 0 ||
            ::ioctl(fd_.n, FBIOGET_FSCREENINFO, &f_) < 0) {
            throw std::runtime_error("cannot open framebuffer " + path);
        }
        if (v_.bits_per_pixel != 16 ||
            v_.red.offset != 11 || v_.red.length != 5 ||
            v_.green.offset != 5 || v_.green.length != 6 ||
            v_.blue.offset != 0 || v_.blue.length != 5 ||
            v_.red.msb_right || v_.green.msb_right || v_.blue.msb_right) {
            throw std::runtime_error("framebuffer is not RGB565");
        }
        if (v_.xres < 160 || v_.yres < 120 || v_.xres > 1920 || v_.yres > 1080 ||
            static_cast<uint64_t>(v_.xoffset + static_cast<uint64_t>(v_.xres)) * 2 > f_.line_length ||
            static_cast<uint64_t>(v_.yoffset + static_cast<uint64_t>(v_.yres)) * f_.line_length > f_.smem_len) {
            throw std::runtime_error("invalid framebuffer geometry");
        }
        mem_ = std::make_unique<MmapRegion>(fd_.n, 0, f_.smem_len, PROT_READ | PROT_WRITE);
    }

    uint32_t width() const noexcept { return v_.xres; }
    uint32_t height() const noexcept { return v_.yres; }
    uint32_t line_length() const noexcept { return f_.line_length; }

    void draw(const Canvas &c) {
        if (c.w != v_.xres || c.h != v_.yres) {
            throw std::runtime_error("canvas size mismatch with framebuffer");
        }
        if (v_.xoffset == 0 && f_.line_length == c.w * 2u) {
            std::memcpy(mem_->data() + static_cast<size_t>(v_.yoffset) * f_.line_length,
                        c.pixels.data(),
                        static_cast<size_t>(c.w) * c.h * 2u);
        } else {
            for (uint32_t y = 0; y < c.h; ++y) {
                std::memcpy(mem_->data() + static_cast<size_t>(y + v_.yoffset) * f_.line_length + v_.xoffset * 2u,
                            c.pixels.data() + static_cast<size_t>(y) * c.w,
                            static_cast<size_t>(c.w) * 2u);
            }
        }
    }

private:
    Fd fd_;
    fb_var_screeninfo v_{};
    fb_fix_screeninfo f_{};
    std::unique_ptr<MmapRegion> mem_;
};

namespace input_detail {

inline bool test_bit(const unsigned long *bits, unsigned n) noexcept {
    constexpr unsigned kBitsPerWord = 8u * sizeof(unsigned long);
    return ((bits[n / kBitsPerWord] >> (n % kBitsPerWord)) & 1ul) != 0;
}

}  // namespace input_detail

struct KeyboardHandle {
    Fd fd;
    std::string path;
    std::string name;
};

// Open Cardputer Zero keyboard (prioritizing tca8418), or an explicit evdev/FIFO path.
inline KeyboardHandle open_keyboard(const std::string &explicit_path = "") {
    namespace fs = std::filesystem;
    if (!explicit_path.empty()) {
        int raw = ::open(explicit_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        return {Fd(raw), explicit_path, "explicit"};
    }
    std::error_code ec;
    if (!fs::exists("/dev/input", ec)) return {};

    struct Cand {
        int rank;
        std::string path;
        std::string name;
    };
    std::vector<Cand> cands;
    for (const auto &entry : fs::directory_iterator("/dev/input", ec)) {
        std::string fname = entry.path().filename().string();
        if (!fname.starts_with("event")) continue;
        std::string p = entry.path().string();
        Fd probe(::open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (!probe) continue;
        unsigned long keys[(KEY_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))]{};
        if (::ioctl(probe.n, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) continue;
        if (!input_detail::test_bit(keys, KEY_ESC) || !input_detail::test_bit(keys, KEY_ENTER)) continue;
        char name_buf[256]{};
        ::ioctl(probe.n, EVIOCGNAME(sizeof(name_buf) - 1), name_buf);
        std::string name(name_buf);
        std::string lower = name;
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        int rank = (lower.find("tca8418") != std::string::npos || lower.find("cardputer") != std::string::npos) ? 0 : 1;
        cands.push_back({rank, p, name});
    }
    if (cands.empty()) return {};
    std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
        return std::tie(a.rank, a.path) < std::tie(b.rank, b.path);
    });
    int raw = ::open(cands.front().path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return {Fd(raw), cands.front().path, cands.front().name};
}

}  // namespace fb
