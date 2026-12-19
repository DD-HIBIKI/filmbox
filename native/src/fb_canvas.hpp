#pragma once
// FilmBox Native — fast RGB565 offscreen canvas with translucent overlays,
// full-bleed aspect-fill preview blitting, and O(1) bitmap font rendering.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace fb {

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

constexpr uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) noexcept {
    return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

constexpr uint16_t pack565(Rgb c) noexcept {
    return pack565(c.r, c.g, c.b);
}

constexpr Rgb unpack565(uint16_t px) noexcept {
    uint8_t r5 = static_cast<uint8_t>((px >> 11) & 0x1F);
    uint8_t g6 = static_cast<uint8_t>((px >> 5) & 0x3F);
    uint8_t b5 = static_cast<uint8_t>(px & 0x1F);
    return {
        static_cast<uint8_t>((r5 << 3) | (r5 >> 2)),
        static_cast<uint8_t>((g6 << 2) | (g6 >> 4)),
        static_cast<uint8_t>((b5 << 3) | (b5 >> 2)),
    };
}

constexpr uint16_t blend565_pixel(uint16_t dst, Rgb src, uint8_t alpha) noexcept {
    uint32_t inv = 255u - alpha;
    Rgb d = unpack565(dst);
    uint8_t r = static_cast<uint8_t>((d.r * inv + src.r * alpha + 127u) / 255u);
    uint8_t g = static_cast<uint8_t>((d.g * inv + src.g * alpha + 127u) / 255u);
    uint8_t b = static_cast<uint8_t>((d.b * inv + src.b * alpha + 127u) / 255u);
    return pack565(r, g, b);
}

namespace font_detail {

inline const std::array<std::string_view, 256> &glyph_table() {
    static const std::array<std::string_view, 256> table = [] {
        std::array<std::string_view, 256> t{};
        struct Entry {
            int ch;
            const char *bits;
        };
        static constexpr Entry entries[] = {
#include "font.inc"
        };
        for (const auto &e : entries) {
            if (e.ch >= 0 && e.ch < 256) {
                t[static_cast<size_t>(e.ch)] = e.bits;
            }
        }
        return t;
    }();
    return table;
}

// Ultra-crisp 3x5 bitmap font for 320x170 Fujifilm retro pixel-art HUD & film box cards.
inline const std::array<std::string_view, 128> &glyph3_table() {
    static const std::array<std::string_view, 128> table = [] {
        std::array<std::string_view, 128> t{};
        t['A'] = "010/101/111/101/101";
        t['B'] = "110/101/110/101/110";
        t['C'] = "011/100/100/100/011";
        t['D'] = "110/101/101/101/110";
        t['E'] = "111/100/110/100/111";
        t['F'] = "111/100/110/100/100";
        t['G'] = "011/100/101/101/011";
        t['H'] = "101/101/111/101/101";
        t['I'] = "111/010/010/010/111";
        t['J'] = "001/001/001/101/010";
        t['K'] = "101/101/110/101/101";
        t['L'] = "100/100/100/100/111";
        t['M'] = "10001/11011/10101/10001/10001";
        t['N'] = "1001/1101/1011/1001/1001";
        t['O'] = "010/101/101/101/010";
        t['P'] = "110/101/110/100/100";
        t['Q'] = "010/101/101/111/011";
        t['R'] = "110/101/110/101/101";
        t['S'] = "011/100/010/001/110";
        t['T'] = "111/010/010/010/010";
        t['U'] = "101/101/101/101/111";
        t['V'] = "101/101/101/101/010";
        t['W'] = "10001/10001/10101/11011/10001";
        t['X'] = "101/101/010/101/101";
        t['Y'] = "101/101/010/010/010";
        t['Z'] = "111/001/010/100/111";
        t['0'] = "111/101/101/101/111";
        t['1'] = "010/110/010/010/111";
        t['2'] = "110/001/010/100/111";
        t['3'] = "110/001/010/001/110";
        t['4'] = "101/101/111/001/001";
        t['5'] = "111/100/110/001/110";
        t['6'] = "011/100/111/101/111";
        t['7'] = "111/001/010/010/010";
        t['8'] = "111/101/111/101/111";
        t['9'] = "111/101/111/001/110";
        t[':'] = "0/1/0/1/0";
        t[';'] = "00/01/00/01/10";
        t['.'] = "0/0/0/0/1";
        t[','] = "00/00/00/01/10";
        t['-'] = "000/000/111/000/000";
        t['+'] = "000/010/111/010/000";
        t['/'] = "001/001/010/100/100";
        t['|'] = "1/1/1/1/1";
        t[' '] = "00/00/00/00/00";
        t['<'] = "001/010/100/010/001";
        t['>'] = "100/010/001/010/100";
        t['['] = "11/10/10/10/11";
        t[']'] = "11/01/01/01/11";
        t['('] = "01/10/10/10/01";
        t[')'] = "10/01/01/01/10";
        t['?'] = "110/001/010/000/010";
        t['!'] = "1/1/1/0/1";
        t['*'] = "000/101/010/101/000";
        t['#'] = "01010/11111/01010/11111/01010";
        t['\''] = "1/1/0/0/0";
        t['_'] = "000/000/000/000/111";
        return t;
    }();
    return table;
}

}  // namespace font_detail

struct Canvas {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint16_t> pixels;

    Canvas(uint32_t width, uint32_t height)
        : w(width), h(height), pixels(static_cast<size_t>(width) * height, 0) {}

    void clear(uint16_t c = 0) {
        std::fill(pixels.begin(), pixels.end(), c);
    }

    inline void put(uint32_t x, uint32_t y, uint16_t c) noexcept {
        if (x < w && y < h) pixels[static_cast<size_t>(y) * w + x] = c;
    }

    inline void put_clipped(int x,
                            int y,
                            uint16_t c,
                            int clip_x0,
                            int clip_y0,
                            int clip_x1,
                            int clip_y1) noexcept {
        if (x >= clip_x0 && x < clip_x1 && y >= clip_y0 && y < clip_y1 &&
            x >= 0 && y >= 0 &&
            static_cast<uint32_t>(x) < w && static_cast<uint32_t>(y) < h) {
            pixels[static_cast<size_t>(y) * w + static_cast<size_t>(x)] = c;
        }
    }

    // Integer Bresenham line clipped strictly inside [clip_x0, clip_x1) x [clip_y0, clip_y1).
    void line_clipped(int x0,
                      int y0,
                      int x1,
                      int y1,
                      uint16_t c,
                      int clip_x0,
                      int clip_y0,
                      int clip_x1,
                      int clip_y1) noexcept {
        const int cx0 = std::max(0, clip_x0);
        const int cy0 = std::max(0, clip_y0);
        const int cx1 = std::min(static_cast<int>(w), clip_x1);
        const int cy1 = std::min(static_cast<int>(h), clip_y1);
        if (cx0 >= cx1 || cy0 >= cy1) return;

        int dx = (x1 >= x0) ? (x1 - x0) : (x0 - x1);
        int dy = (y1 >= y0) ? (y1 - y0) : (y0 - y1);
        int sx = (x0 < x1) ? 1 : -1;
        int sy = (y0 < y1) ? 1 : -1;
        int err = dx - dy;

        for (int guard = 0; guard <= dx + dy + 2; ++guard) {
            if (x0 >= cx0 && x0 < cx1 && y0 >= cy0 && y0 < cy1) {
                pixels[static_cast<size_t>(y0) * w + static_cast<size_t>(x0)] = c;
            }
            if (x0 == x1 && y0 == y1) break;
            const int e2 = err * 2;
            if (e2 > -dy) {
                err -= dy;
                x0 += sx;
            }
            if (e2 < dx) {
                err += dx;
                y0 += sy;
            }
        }
    }

    void line(int x0, int y0, int x1, int y1, uint16_t c) noexcept {
        line_clipped(x0, y0, x1, y1, c, 0, 0, static_cast<int>(w), static_cast<int>(h));
    }

    // Crisp 1-px integer Midpoint Circle clipped inside [clip_x0, clip_x1) x [clip_y0, clip_y1).
    void circle_clipped(int cx,
                        int cy,
                        int r,
                        uint16_t c,
                        int clip_x0,
                        int clip_y0,
                        int clip_x1,
                        int clip_y1) noexcept {
        if (r < 0) return;
        const int cx0 = std::max(0, clip_x0);
        const int cy0 = std::max(0, clip_y0);
        const int cx1 = std::min(static_cast<int>(w), clip_x1);
        const int cy1 = std::min(static_cast<int>(h), clip_y1);
        if (cx0 >= cx1 || cy0 >= cy1) return;
        if (r == 0) {
            put_clipped(cx, cy, c, cx0, cy0, cx1, cy1);
            return;
        }
        int x = r;
        int y = 0;
        int err = 1 - r;
        while (x >= y) {
            put_clipped(cx + x, cy + y, c, cx0, cy0, cx1, cy1);
            put_clipped(cx + y, cy + x, c, cx0, cy0, cx1, cy1);
            put_clipped(cx - y, cy + x, c, cx0, cy0, cx1, cy1);
            put_clipped(cx - x, cy + y, c, cx0, cy0, cx1, cy1);
            put_clipped(cx - x, cy - y, c, cx0, cy0, cx1, cy1);
            put_clipped(cx - y, cy - x, c, cx0, cy0, cx1, cy1);
            put_clipped(cx + y, cy - x, c, cx0, cy0, cx1, cy1);
            put_clipped(cx + x, cy - y, c, cx0, cy0, cx1, cy1);
            ++y;
            if (err < 0) {
                err += 2 * y + 1;
            } else {
                --x;
                err += 2 * (y - x) + 1;
            }
        }
    }

    inline void blend_put(uint32_t x, uint32_t y, Rgb src, uint8_t alpha) noexcept {
        if (x < w && y < h) {
            uint16_t &dst = pixels[static_cast<size_t>(y) * w + x];
            dst = blend565_pixel(dst, src, alpha);
        }
    }

    void rect(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, uint16_t c) {
        if (x >= w || y >= h || rw == 0 || rh == 0) return;
        rw = std::min(rw, w - x);
        rh = std::min(rh, h - y);
        for (uint32_t row = y; row < y + rh; ++row) {
            std::fill_n(pixels.data() + static_cast<size_t>(row) * w + x, rw, c);
        }
    }

    void frame_rect(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, uint16_t c) {
        if (rw == 0 || rh == 0) return;
        rect(x, y, rw, 1, c);
        if (rh > 1) rect(x, y + rh - 1, rw, 1, c);
        rect(x, y, 1, rh, c);
        if (rw > 1) rect(x + rw - 1, y, 1, rh, c);
    }

    void bevel_box(uint32_t x,
                   uint32_t y,
                   uint32_t rw,
                   uint32_t rh,
                   uint16_t fill,
                   uint16_t hi,
                   uint16_t lo,
                   bool recessed = false) {
        if (rw == 0 || rh == 0) return;
        rect(x, y, rw, rh, fill);
        uint16_t top_c = recessed ? lo : hi;
        uint16_t bot_c = recessed ? hi : lo;
        rect(x, y, rw, 1, top_c);
        rect(x, y, 1, rh, top_c);
        if (rh > 1) rect(x, y + rh - 1, rw, 1, bot_c);
        if (rw > 1) rect(x + rw - 1, y, 1, rh, bot_c);
    }

    // Fujifilm vulcanite leatherette pixel grain texture.
    void leatherette(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh) {
        if (x >= w || y >= h || rw == 0 || rh == 0) return;
        const uint32_t x1 = std::min(w, x + rw);
        const uint32_t y1 = std::min(h, y + rh);
        static constexpr uint16_t kA = pack565(24, 26, 31);
        static constexpr uint16_t kB = pack565(32, 35, 42);
        static constexpr uint16_t kC = pack565(16, 18, 22);
        for (uint32_t yy = y; yy < y1; ++yy) {
            uint16_t *line = pixels.data() + static_cast<size_t>(yy) * w;
            for (uint32_t xx = x; xx < x1; ++xx) {
                uint32_t m = ((xx * 3u + yy * 5u) ^ (xx * 7u - yy * 2u)) & 7u;
                line[xx] = (m == 0u) ? kB : ((m == 3u || m == 6u) ? kC : kA);
            }
        }
    }

    // Anodized brushed-silver magnesium top-plate in crisp horizontal pixel bands.
    void brushed_silver(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh) {
        if (x >= w || y >= h || rw == 0 || rh == 0) return;
        const uint32_t x1 = std::min(w, x + rw);
        const uint32_t y1 = std::min(h, y + rh);
        static constexpr uint16_t kHi = pack565(238, 241, 244);
        static constexpr uint16_t kHi2 = pack565(224, 228, 232);
        static constexpr uint16_t kBody = pack565(210, 215, 220);
        static constexpr uint16_t kBrush = pack565(196, 202, 208);
        static constexpr uint16_t kGrainHi = pack565(220, 224, 229);
        static constexpr uint16_t kMid = pack565(166, 173, 181);
        static constexpr uint16_t kDark = pack565(118, 125, 134);
        static constexpr uint16_t kEdge = pack565(72, 77, 84);
        for (uint32_t yy = y; yy < y1; ++yy) {
            const uint32_t rel = yy - y;
            uint16_t base = kBody;
            if (rel == 0) base = kHi;
            else if (rel == 1) base = kHi2;
            else if (rel + 2 == rh) base = kDark;
            else if (rel + 1 == rh) base = kEdge;
            else if ((rel % 3u) == 0u) base = kBrush;
            uint16_t *line = pixels.data() + static_cast<size_t>(yy) * w;
            const bool band = (rel >= 2 && rel + 2 < rh);
            for (uint32_t xx = x; xx < x1; ++xx) {
                if (band && (((xx / 6u + rel * 5u) % 9u) == 0u)) {
                    line[xx] = ((rel & 1u) == 0u) ? kMid : kGrainHi;
                } else {
                    line[xx] = base;
                }
            }
        }
    }

    // Horizontal pixel-art knurled metallic thumb wheel (shift animates teeth as film changes).
    void knurled_bar(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, int shift = 0) {
        if (rw < 4 || rh < 4) return;
        static constexpr uint16_t kHi = pack565(238, 241, 244);
        static constexpr uint16_t kBody = pack565(210, 215, 220);
        static constexpr uint16_t kMid = pack565(166, 173, 181);
        static constexpr uint16_t kDark = pack565(118, 125, 134);
        static constexpr uint16_t kEdge = pack565(72, 77, 84);
        static constexpr uint16_t kBlk = pack565(20, 22, 26);
        rect(x, y, rw, rh, kDark);
        for (uint32_t xx = x + 1; xx + 1 < x + rw; ++xx) {
            int t = (static_cast<int>(xx - x) + shift) % 3;
            if (t < 0) t += 3;
            uint16_t col_hi = (t == 0) ? kEdge : ((t == 1) ? kHi : kBody);
            uint16_t col_mid = (t == 0) ? kDark : ((t == 1) ? kBody : kMid);
            uint16_t col_lo = (t == 0) ? kBlk : ((t == 1) ? kMid : kDark);
            for (uint32_t yy = y + 1; yy + 1 < y + rh; ++yy) {
                uint32_t ry = yy - y;
                put(xx, yy, (ry <= 1) ? col_hi : ((ry + 2 >= rh) ? col_lo : col_mid));
            }
        }
        frame_rect(x, y, rw, rh, kEdge);
    }

    // Translucent alpha-blended fill (alpha: 0 = transparent, 255 = solid tint).
    void blend_rect(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, Rgb tint, uint8_t alpha) {
        if (x >= w || y >= h || rw == 0 || rh == 0 || alpha == 0) return;
        if (alpha == 255) {
            rect(x, y, rw, rh, pack565(tint));
            return;
        }
        rw = std::min(rw, w - x);
        rh = std::min(rh, h - y);
        for (uint32_t row = y; row < y + rh; ++row) {
            uint16_t *line = pixels.data() + static_cast<size_t>(row) * w + x;
            for (uint32_t col = 0; col < rw; ++col) {
                line[col] = blend565_pixel(line[col], tint, alpha);
            }
        }
    }

    // Full-bleed aspect-fill (cover) RGB/BGR888 frame blit into entire canvas.
    // Fast 1:1 path when source size matches canvas (320x170 -> 320x170).
    void fill_rgb(const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t src_stride = 0, bool bgr = false) {
        if (!src || sw == 0 || sh == 0 || w == 0 || h == 0) return;
        const uint32_t stride = src_stride ? src_stride : sw * 3u;

        if (sw == w && sh == h) {
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t *srow = src + static_cast<size_t>(y) * stride;
                uint16_t *drow = pixels.data() + static_cast<size_t>(y) * w;
                if (!bgr) {
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint8_t *p = srow + x * 3u;
                        drow[x] = pack565(p[0], p[1], p[2]);
                    }
                } else {
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint8_t *p = srow + x * 3u;
                        drow[x] = pack565(p[2], p[1], p[0]);
                    }
                }
            }
            return;
        }

        // Aspect-fill (cover) centre crop from source into (w, h).
        uint32_t crop_w = sw;
        uint32_t crop_h = sh;
        if (static_cast<uint64_t>(sw) * h > static_cast<uint64_t>(sh) * w) {
            crop_w = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sh) * w / h));
        } else {
            crop_h = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sw) * h / w));
        }
        const uint32_t ox = (sw - crop_w) / 2u;
        const uint32_t oy = (sh - crop_h) / 2u;

        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t sy = oy + static_cast<uint32_t>(static_cast<uint64_t>(y) * crop_h / h);
            const uint8_t *srow = src + static_cast<size_t>(sy) * stride;
            uint16_t *drow = pixels.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t sx = ox + static_cast<uint32_t>(static_cast<uint64_t>(x) * crop_w / w);
                const uint8_t *p = srow + sx * 3u;
                drow[x] = bgr ? pack565(p[2], p[1], p[0]) : pack565(p[0], p[1], p[2]);
            }
        }
    }

    // Aspect-fill (cover) RGB/BGR888 blit into a sub-rectangle (used by split-screen LookPicker preview).
    void blit_rgb_rect(uint32_t dx,
                       uint32_t dy,
                       uint32_t dw,
                       uint32_t dh,
                       const uint8_t *src,
                       uint32_t sw,
                       uint32_t sh,
                       bool bgr = false) {
        if (!src || sw == 0 || sh == 0 || dx >= w || dy >= h || dw == 0 || dh == 0) return;
        const uint32_t rw = std::min(dw, w - dx);
        const uint32_t rh = std::min(dh, h - dy);
        uint32_t crop_w = sw;
        uint32_t crop_h = sh;
        if (static_cast<uint64_t>(sw) * rh > static_cast<uint64_t>(sh) * rw) {
            crop_w = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sh) * rw / rh));
        } else {
            crop_h = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sw) * rh / rw));
        }
        const uint32_t ox = (sw - crop_w) / 2u;
        const uint32_t oy = (sh - crop_h) / 2u;

        for (uint32_t y = 0; y < rh; ++y) {
            const uint32_t sy = oy + static_cast<uint32_t>(static_cast<uint64_t>(y) * crop_h / rh);
            const uint8_t *srow = src + static_cast<size_t>(sy) * sw * 3u;
            uint16_t *drow = pixels.data() + static_cast<size_t>(dy + y) * w + dx;
            for (uint32_t x = 0; x < rw; ++x) {
                const uint32_t sx = ox + static_cast<uint32_t>(static_cast<uint64_t>(x) * crop_w / rw);
                const uint8_t *p = srow + sx * 3u;
                drow[x] = bgr ? pack565(p[2], p[1], p[0]) : pack565(p[0], p[1], p[2]);
            }
        }
    }

    // Aspect-FIT (contain, zero cropping) RGB/BGR888 blit centered inside [dx, dy, dw, dh].
    // Writes the actual placed image rectangle to out_x/y/w/h if provided.
    void blit_rgb_fit(uint32_t dx,
                      uint32_t dy,
                      uint32_t dw,
                      uint32_t dh,
                      const uint8_t *src,
                      uint32_t sw,
                      uint32_t sh,
                      bool bgr = false,
                      uint16_t bg_col = pack565(12, 13, 16),
                      uint32_t *out_x = nullptr,
                      uint32_t *out_y = nullptr,
                      uint32_t *out_w = nullptr,
                      uint32_t *out_h = nullptr) {
        if (dx >= w || dy >= h || dw == 0 || dh == 0) return;
        const uint32_t rw = std::min(dw, w - dx);
        const uint32_t rh = std::min(dh, h - dy);
        rect(dx, dy, rw, rh, bg_col);
        if (!src || sw == 0 || sh == 0) return;

        uint32_t fw = rw;
        uint32_t fh = rh;
        if (static_cast<uint64_t>(sw) * rh > static_cast<uint64_t>(sh) * rw) {
            fh = std::max<uint32_t>(1u, static_cast<uint32_t>(static_cast<uint64_t>(rw) * sh / sw));
        } else {
            fw = std::max<uint32_t>(1u, static_cast<uint32_t>(static_cast<uint64_t>(rh) * sw / sh));
        }
        const uint32_t px = dx + (rw - fw) / 2u;
        const uint32_t py = dy + (rh - fh) / 2u;

        // Fast 1:1 exact pixel copy when source matches fitted target (e.g. 226x170 in Option B OVF)
        if (sw == fw && sh == fh) {
            for (uint32_t y = 0; y < fh; ++y) {
                const uint8_t *srow = src + static_cast<size_t>(y) * sw * 3u;
                uint16_t *drow = pixels.data() + static_cast<size_t>(py + y) * w + px;
                if (!bgr) {
                    for (uint32_t x = 0; x < fw; ++x) {
                        const uint8_t *p = srow + x * 3u;
                        drow[x] = pack565(p[0], p[1], p[2]);
                    }
                } else {
                    for (uint32_t x = 0; x < fw; ++x) {
                        const uint8_t *p = srow + x * 3u;
                        drow[x] = pack565(p[2], p[1], p[0]);
                    }
                }
            }
        } else {
            for (uint32_t y = 0; y < fh; ++y) {
                const uint32_t sy = static_cast<uint32_t>(static_cast<uint64_t>(y) * sh / fh);
                const uint8_t *srow = src + static_cast<size_t>(sy) * sw * 3u;
                uint16_t *drow = pixels.data() + static_cast<size_t>(py + y) * w + px;
                for (uint32_t x = 0; x < fw; ++x) {
                    const uint32_t sx = static_cast<uint32_t>(static_cast<uint64_t>(x) * sw / fw);
                    const uint8_t *p = srow + sx * 3u;
                    drow[x] = bgr ? pack565(p[2], p[1], p[0]) : pack565(p[0], p[1], p[2]);
                }
            }
        }
        if (out_x) *out_x = px;
        if (out_y) *out_y = py;
        if (out_w) *out_w = fw;
        if (out_h) *out_h = fh;
    }

    static uint32_t text_width(std::string_view s, uint32_t scale = 1) {
        if (s.empty() || scale == 0) return 0;
        const auto &table = font_detail::glyph_table();
        const std::string_view fallback = table['?'];
        uint32_t total = 0;
        for (unsigned char ch : s) {
            unsigned char lookup = ch;
            if (table[lookup].empty() && lookup >= 'a' && lookup <= 'z') {
                lookup = static_cast<unsigned char>(lookup - 'a' + 'A');
            }
            std::string_view g = table[lookup].empty() ? fallback : table[lookup];
            uint32_t xx = 0, maxw = 0;
            for (char b : g) {
                if (b == '/') {
                    maxw = std::max(maxw, xx);
                    xx = 0;
                } else {
                    ++xx;
                }
            }
            total += (std::max(maxw, xx) + 1u) * scale;
        }
        return total > scale ? total - scale : total;
    }

    void text(uint32_t x, uint32_t y, std::string_view s, uint16_t c, uint32_t scale = 1) {
        if (scale == 0) return;
        const auto &table = font_detail::glyph_table();
        const std::string_view fallback = table['?'];
        for (unsigned char ch : s) {
            // Convert lowercase to uppercase if glyph is missing (font.inc is uppercase ASCII)
            unsigned char lookup = ch;
            if (table[lookup].empty() && lookup >= 'a' && lookup <= 'z') {
                lookup = static_cast<unsigned char>(lookup - 'a' + 'A');
            }
            std::string_view g = table[lookup].empty() ? fallback : table[lookup];
            uint32_t xx = 0, yy = 0, maxw = 0;
            for (char b : g) {
                if (b == '/') {
                    maxw = std::max(maxw, xx);
                    xx = 0;
                    ++yy;
                } else {
                    if (b == '1') rect(x + xx * scale, y + yy * scale, scale, scale, c);
                    ++xx;
                }
            }
            x += (std::max(maxw, xx) + 1u) * scale;
            if (x >= w) break;
        }
    }

    static uint32_t text3_width(std::string_view s, uint32_t scale = 1) {
        if (s.empty() || scale == 0) return 0;
        const auto &table = font_detail::glyph3_table();
        const std::string_view space = table[' '];
        uint32_t total = 0;
        for (unsigned char ch : s) {
            unsigned char lookup = ch;
            if (lookup >= 'a' && lookup <= 'z') lookup = static_cast<unsigned char>(lookup - 'a' + 'A');
            std::string_view g = (lookup < 128 && !table[lookup].empty()) ? table[lookup] : space;
            uint32_t xx = 0, maxw = 0;
            for (char b : g) {
                if (b == '/') {
                    maxw = std::max(maxw, xx);
                    xx = 0;
                } else {
                    ++xx;
                }
            }
            total += (std::max(maxw, xx) + 1u) * scale;
        }
        return total > scale ? total - scale : total;
    }

    void text3(uint32_t x, uint32_t y, std::string_view s, uint16_t c, uint32_t scale = 1) {
        if (scale == 0) return;
        const auto &table = font_detail::glyph3_table();
        const std::string_view space = table[' '];
        for (unsigned char ch : s) {
            unsigned char lookup = ch;
            if (lookup >= 'a' && lookup <= 'z') lookup = static_cast<unsigned char>(lookup - 'a' + 'A');
            std::string_view g = (lookup < 128 && !table[lookup].empty()) ? table[lookup] : space;
            uint32_t xx = 0, yy = 0, maxw = 0;
            for (char b : g) {
                if (b == '/') {
                    maxw = std::max(maxw, xx);
                    xx = 0;
                    ++yy;
                } else {
                    if (b == '1') rect(x + xx * scale, y + yy * scale, scale, scale, c);
                    ++xx;
                }
            }
            x += (std::max(maxw, xx) + 1u) * scale;
            if (x >= w) break;
        }
    }
};

}  // namespace fb
