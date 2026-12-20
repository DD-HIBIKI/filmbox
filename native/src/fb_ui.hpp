#pragma once
// FilmBox Native — Fujifilm X-Pro3 / X100 Retro Pixel-Art UI (320x170 RGB565).
// Default view: Option C (X-Pro3 Left Film Box Sub-LCD + Horizontal Knurled Silver Dial).
// Press T: flip to Option B (100% Full-Bleed OVF + Floating Corner Mechanical Silver Dial).
// Pure integer pixel primitives + crisp 3x5 & 5x7 bitmap fonts; zero anti-aliasing.

#include "fb_canvas.hpp"
#include "fb_settings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fb {

namespace palette {
// Authentic Fujifilm X100 / X-Pro brushed magnesium silver, dark vulcanite leatherette & crimson accents
inline constexpr Rgb kBgRgb{20, 22, 26};
inline constexpr Rgb kPanelTint{14, 16, 20};
inline constexpr Rgb kBarTint{18, 20, 26};
inline constexpr Rgb kHintTint{12, 14, 18};

inline constexpr uint16_t kSilverHi    = pack565(238, 241, 244);
inline constexpr uint16_t kSilverBody  = pack565(210, 215, 220);
inline constexpr uint16_t kSilverBrush = pack565(196, 202, 208);
inline constexpr uint16_t kSilverMid   = pack565(166, 173, 181);
inline constexpr uint16_t kSilverDark  = pack565(118, 125, 134);
inline constexpr uint16_t kSilverEdge  = pack565(72, 77, 84);

inline constexpr uint16_t kBodyBlack   = pack565(20, 22, 26);
inline constexpr uint16_t kCharcoal    = pack565(38, 42, 49);
inline constexpr uint16_t kGunmetal    = pack565(58, 63, 73);

inline constexpr uint16_t kFujiRed     = pack565(228, 45, 42);
inline constexpr uint16_t kFujiRedHi   = pack565(255, 92, 84);
inline constexpr uint16_t kFujiRedDk   = pack565(146, 24, 22);

inline constexpr uint16_t kLedAmber    = pack565(246, 186, 68);
inline constexpr uint16_t kLedGreen    = pack565(94, 226, 168);
inline constexpr uint16_t kQuartzOrange = pack565(255, 114, 26);
inline constexpr uint16_t kPaper       = pack565(242, 240, 234);
inline constexpr uint16_t kMuted       = pack565(164, 172, 182);
inline constexpr uint16_t kDimText     = pack565(108, 116, 126);

// Semantic aliases used across Gallery, Wi-Fi QR Share & overlays for cohesive Fujifilm styling
inline constexpr uint16_t kBg          = kBodyBlack;
inline constexpr uint16_t kMint        = kLedGreen;
inline constexpr uint16_t kMagenta     = kFujiRedHi;
inline constexpr uint16_t kAmber       = kLedAmber;
inline constexpr uint16_t kActiveFill  = pack565(46, 56, 66);
inline constexpr uint16_t kIdleFill    = pack565(28, 31, 37);
inline constexpr uint16_t kIdleBorder  = kGunmetal;
inline constexpr uint16_t kDarkText    = pack565(26, 29, 36);
inline constexpr uint16_t kHeaderBg    = pack565(30, 34, 41);
}  // namespace palette

enum class Mode {
    Photo = 0,
    Gif = 1,
    Video = 2,
    Timelapse = 3,
};

inline constexpr std::array<const char *, 4> kModeNames{
    "PHOTO", "GIF", "VIDEO", "LAPSE"
};

struct UiState {
    Mode mode = Mode::Photo;
    double fps = 0.0;
    bool busy = false;
    bool shutter_pressed = false;
    bool recording = false;
    bool rec_audio = false;
    double rec_sec = 0.0;
    bool lapsing = false;
    uint32_t lapse_frames = 0;
    int lapse_next_sec = 0;
    size_t filter_idx = 0;
    size_t filter_count = 1;
    std::string active_engine = "CPU";
    std::string status = "READY";
    bool status_error = false;
    bool has_luts = false;
    bool imu_available = false;
    bool level_valid = false;
    bool level_locked = false;
    bool level_overhead = false;
    int level_portrait = 0;       // 0 = landscape, +1 = portrait CW (+90 deg), -1 = portrait CCW (-90 deg)
    float level_roll_deg = 0.0f;
    float level_pitch_deg = 0.0f;
    float level_flat_x_deg = 0.0f;
    float level_flat_y_deg = 0.0f;
    bool hide_level_overlay = false;
};

struct ViewRect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
};

inline ViewRect viewfinder_rect(const Canvas &c, const Settings &s) noexcept {
    if (s.ui_view == "ovf") {
        return {0u, 0u, c.w, c.h};
    }
    const uint32_t vx = 79u;
    const uint32_t vy = 21u;
    const uint32_t vw = (c.w > vx + 5u) ? (c.w - vx - 5u) : 100u;
    const uint32_t vh = (c.h > vy + 19u) ? (c.h - vy - 19u) : 80u;
    return {vx, vy, vw, vh};
}

// Authentic X-Pro3 Sub-LCD film canister / carton visual theme per film simulation
struct FilmCardStyle {
    uint16_t top_col;
    uint16_t stripe_col;
    uint16_t body_col;
    bool dark_text;
    std::string brand;
    std::string code;
    std::string line1;
    std::string line2;
};

inline FilmCardStyle film_card_style(std::string_view filter) {
    if (!filter.starts_with(kLutPrefix)) {
        return {
            pack565(56, 62, 70), palette::kSilverHi, pack565(234, 232, 226), true,
            "DIGITAL", "RAW", "NORMAL", "ORIGINAL"
        };
    }
    std::string_view stem = filter.substr(kLutPrefix.size());
    if (stem == "fuji_classic_chrome") {
        return {pack565(46, 78, 96), palette::kFujiRed, pack565(232, 228, 218), true,
                "FUJIFILM", "CC", "CLASSIC", "CHROME"};
    }
    if (stem == "fuji_acros") {
        return {pack565(28, 30, 34), palette::kSilverHi, pack565(42, 45, 50), false,
                "FUJIFILM", "AC", "ACROS", "100 B&W"};
    }
    if (stem == "fuji_provia") {
        return {pack565(22, 108, 78), palette::kSilverHi, pack565(238, 240, 236), true,
                "FUJIFILM", "PR", "PROVIA", "100F"};
    }
    if (stem == "fuji_velvia") {
        return {pack565(24, 98, 66), palette::kLedAmber, pack565(228, 238, 224), true,
                "FUJIFILM", "VL", "VELVIA", "50 VIVID"};
    }
    if (stem == "fuji_astia") {
        return {pack565(132, 62, 82), palette::kSilverHi, pack565(242, 234, 232), true,
                "FUJIFILM", "AS", "ASTIA", "SOFT"};
    }
    if (stem == "p_cn_abpy" || stem == "look_classic_neg") {
        return {pack565(34, 84, 86), palette::kFujiRed, pack565(238, 230, 212), true,
                "FUJIFILM", "NC", "CLASSIC", "NEG"};
    }
    if (stem == "p_nn_abpy" || stem == "look_nostalgic_neg") {
        return {pack565(156, 76, 36), palette::kFujiRed, pack565(244, 232, 206), true,
                "FUJIFILM", "NN", "NOSTALGIC", "NEG"};
    }
    if (stem == "hasselblad_natural") {
        return {pack565(44, 48, 56), palette::kLedAmber, pack565(236, 236, 234), true,
                "HASSELBLAD", "HN", "NATURAL", "COLOR"};
    }
    if (stem == "kodak_portra_400") {
        return {pack565(186, 128, 34), palette::kFujiRed, pack565(244, 234, 204), true,
                "KODAK", "P4", "PORTRA", "400"};
    }
    if (stem == "kodak_ektar_100") {
        return {pack565(178, 38, 36), palette::kLedAmber, pack565(244, 236, 218), true,
                "KODAK", "EK", "EKTAR", "100"};
    }
    if (stem == "kodak_kodachrome_64") {
        return {pack565(142, 46, 36), palette::kLedAmber, pack565(240, 228, 202), true,
                "KODAK", "K6", "KODACHR", "64"};
    }

    // Generic custom uploaded .cube LUT -> clean emerald/silver Fujifilm custom card
    std::string lbl = format_filter_label(filter);
    std::string l1 = lbl, l2;
    size_t sp = lbl.find(' ');
    if (sp != std::string::npos) {
        l1 = lbl.substr(0, sp);
        l2 = lbl.substr(sp + 1);
    }
    if (l1.size() > 11) l1.resize(11);
    if (l2.size() > 11) l2.resize(11);
    if (l2.empty()) l2 = "CUSTOM";
    std::string code;
    if (!l1.empty()) code.push_back(l1[0]);
    if (!l2.empty() && l2 != "CUSTOM") code.push_back(l2[0]);
    else if (l1.size() > 1) code.push_back(l1[1]);
    if (code.empty()) code = "LT";
    return {pack565(32, 92, 84), palette::kFujiRed, pack565(232, 234, 228), true,
            "CUSTOM LUT", code, l1, l2};
}

inline void draw_ovf_brackets(Canvas &c, uint32_t x, uint32_t y, uint32_t rw, uint32_t rh,
                              uint16_t col = palette::kPaper, uint32_t corner = 9) {
    if (rw < corner * 2u || rh < corner * 2u) return;
    // 4 crisp optical rangefinder brightline L-corners
    c.rect(x, y, corner, 1, col);
    c.rect(x, y, 1, corner, col);
    c.rect(x + rw - corner, y, corner, 1, col);
    c.rect(x + rw - 1, y, 1, corner, col);
    c.rect(x, y + rh - 1, corner, 1, col);
    c.rect(x, y + rh - corner, 1, corner, col);
    c.rect(x + rw - corner, y + rh - 1, corner, 1, col);
    c.rect(x + rw - 1, y + rh - corner, 1, corner, col);
    // Subtle center rangefinder micro-cross
    uint32_t mx = x + rw / 2u;
    uint32_t my = y + rh / 2u;
    c.rect(mx - 3, my, 2, 1, col);
    c.rect(mx + 2, my, 2, 1, col);
    c.rect(mx, my - 3, 1, 2, col);
    c.rect(mx, my + 2, 1, 2, col);
}

// Multi-axis electronic level overlay anchored to the active viewfinder center.
// Default (Scheme E): Open-center wide split horizon (24 px clear focus window, 68 px span)
// + outer fixed '+' reference ticks + bottom-right 3x5 micro angle pill.
// Auto-rotates vertically when held in portrait (+-90 deg with hysteresis) and
// auto-switches to Scheme C bullseye crosshair when |pitch| > 70 deg (overhead/flatlay).
inline void draw_level_overlay(Canvas &c,
                               const UiState &st,
                               uint32_t ix,
                               uint32_t iy,
                               uint32_t iw,
                               uint32_t ih,
                               uint32_t clip_y0,
                               uint32_t clip_y1,
                               uint32_t bracket_right,
                               uint32_t bracket_bottom,
                               uint32_t bracket_leg,
                               bool pill_blocked) {
    if (!st.level_valid || st.hide_level_overlay || iw < 56u || ih < 40u) return;

    const int cx = static_cast<int>(ix + iw / 2u);
    const int cy = static_cast<int>(iy + ih / 2u);
    const int cx0 = static_cast<int>(ix) + 2;
    const int cy0 = static_cast<int>(clip_y0);
    const int cx1 = static_cast<int>(ix + iw) - 2;
    const int cy1 = static_cast<int>(clip_y1);
    if (cx0 >= cx1 || cy0 >= cy1) return;

    static constexpr uint16_t kShadow = pack565(12, 14, 18);
    const bool locked = st.level_locked;

    auto shadow_line = [&](int x0, int y0, int x1, int y1, uint16_t col, int sdx = 0, int sdy = 1) {
        c.line_clipped(x0 + sdx, y0 + sdy, x1 + sdx, y1 + sdy, kShadow, cx0, cy0, cx1, cy1);
        c.line_clipped(x0, y0, x1, y1, col, cx0, cy0, cx1, cy1);
    };

    if (st.level_overhead) {
        // Scheme C — Bullseye 2D Crosshair (auto-activated at |pitch| > 70 deg)
        const int r_outer = std::min(16, std::max(10, std::min(static_cast<int>(iw), static_cast<int>(ih)) / 4));
        const uint16_t ring_col = locked ? palette::kLedGreen : palette::kSilverMid;

        c.circle_clipped(cx, cy + 1, r_outer, kShadow, cx0, cy0, cx1, cy1);
        // 4 cardinal ticks spanning r_outer - 3 .. r_outer + 4 (shadows before foreground)
        const int t_in = r_outer - 3;
        const int t_out = r_outer + 4;
        c.line_clipped(cx - t_out, cy + 1, cx - t_in, cy + 1, kShadow, cx0, cy0, cx1, cy1);
        c.line_clipped(cx + t_in, cy + 1, cx + t_out, cy + 1, kShadow, cx0, cy0, cx1, cy1);
        c.line_clipped(cx + 1, cy - t_out, cx + 1, cy - t_in, kShadow, cx0, cy0, cx1, cy1);
        c.line_clipped(cx + 1, cy + t_in, cx + 1, cy + t_out, kShadow, cx0, cy0, cx1, cy1);

        c.circle_clipped(cx, cy, r_outer, ring_col, cx0, cy0, cx1, cy1);
        c.line_clipped(cx - t_out, cy, cx - t_in, cy, ring_col, cx0, cy0, cx1, cy1);
        c.line_clipped(cx + t_in, cy, cx + t_out, cy, ring_col, cx0, cy0, cx1, cy1);
        c.line_clipped(cx, cy - t_out, cx, cy - t_in, ring_col, cx0, cy0, cx1, cy1);
        c.line_clipped(cx, cy + t_in, cx, cy + t_out, ring_col, cx0, cy0, cx1, cy1);

        if (!locked) {
            // Subtle fixed center reference cross when target reticle has drifted off-center
            c.line_clipped(cx - 3, cy + 1, cx + 3, cy + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + 1, cy - 3, cx + 1, cy + 3, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx - 3, cy, cx + 3, cy, palette::kSilverMid, cx0, cy0, cx1, cy1);
            c.line_clipped(cx, cy - 3, cx, cy + 3, palette::kSilverMid, cx0, cy0, cx1, cy1);
        }

        // Floating r=5 target reticle (1.0 px/deg, clamped inside outer ring)
        int tx = cx;
        int ty = cy;
        const uint16_t ret_col = locked ? palette::kLedGreen : palette::kLedAmber;
        if (!locked) {
            float fx = st.level_flat_x_deg;
            float fy = st.level_flat_y_deg;
            const float max_r = static_cast<float>(std::max(4, r_outer - 2));
            const float dist = std::hypot(fx, fy);
            if (dist > max_r && dist > 1e-4f) {
                fx *= max_r / dist;
                fy *= max_r / dist;
            }
            tx = cx + static_cast<int>(std::lround(fx));
            ty = cy + static_cast<int>(std::lround(fy));
        }

        c.circle_clipped(tx, ty + 1, 5, kShadow, cx0, cy0, cx1, cy1);
        if (locked) {
            c.circle_clipped(tx, ty, 5, ret_col, cx0, cy0, cx1, cy1);
            // Solid green bullseye core when locked flat
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    c.put_clipped(cx + dx, cy + dy, palette::kLedGreen, cx0, cy0, cx1, cy1);
                }
            }
            c.put_clipped(cx - 2, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.put_clipped(cx + 2, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.put_clipped(cx, cy - 2, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.put_clipped(cx, cy + 2, palette::kLedGreen, cx0, cy0, cx1, cy1);
        } else {
            // Shadows first, then crisp foreground ring + 4 reticle ticks + center dot
            c.line_clipped(tx - 7, ty + 1, tx - 4, ty + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(tx + 4, ty + 1, tx + 7, ty + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(tx + 1, ty - 7, tx + 1, ty - 4, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(tx + 1, ty + 4, tx + 1, ty + 7, kShadow, cx0, cy0, cx1, cy1);
            c.put_clipped(tx, ty + 1, kShadow, cx0, cy0, cx1, cy1);

            c.circle_clipped(tx, ty, 5, ret_col, cx0, cy0, cx1, cy1);
            c.line_clipped(tx - 7, ty, tx - 4, ty, ret_col, cx0, cy0, cx1, cy1);
            c.line_clipped(tx + 4, ty, tx + 7, ty, ret_col, cx0, cy0, cx1, cy1);
            c.line_clipped(tx, ty - 7, tx, ty - 4, ret_col, cx0, cy0, cx1, cy1);
            c.line_clipped(tx, ty + 4, tx, ty + 7, ret_col, cx0, cy0, cx1, cy1);
            c.put_clipped(tx, ty, ret_col, cx0, cy0, cx1, cy1);
        }
    } else if (st.level_portrait != 0) {
        // Scheme E (Portrait) — Open-Center Vertical Split Horizon (auto-rotated +-90 deg)
        const int max_half = std::max(24, static_cast<int>(ih / 2u) - 10);
        const int r_ref = std::min(37, max_half);
        const int r_out = std::min(34, r_ref - 3);
        const int r_in = std::min(12, std::max(6, r_out / 3));
        const uint16_t line_col = locked ? palette::kLedGreen : palette::kPaper;

        // Fixed outer '+' reference brackets at (cx, cy +- r_ref) (shadows before foreground)
        for (int side : {-1, 1}) {
            const int ry = cy + side * r_ref;
            c.line_clipped(cx - 3, ry + 1, cx + 3, ry + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + 1, ry - 2, cx + 1, ry + 2, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx - 3, ry, cx + 3, ry, line_col, cx0, cy0, cx1, cy1);
            c.line_clipped(cx, ry - 2, cx, ry + 2, line_col, cx0, cy0, cx1, cy1);
        }

        if (locked) {
            // Dead-vertical green horizon lock + crisp 2-px inner serifs pointing toward world-UP
            // (Portrait CW +1 -> sky is screen left -x; Portrait CCW -1 -> sky is screen right +x)
            const int up_dx = (st.level_portrait > 0) ? -1 : 1;
            const int sx0 = std::min(cx, cx + up_dx * 2);
            const int sx1 = std::max(cx, cx + up_dx * 2);
            c.line_clipped(cx + 1, cy - r_out, cx + 1, cy - r_in, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + 1, cy + r_in, cx + 1, cy + r_out, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(sx0, cy - r_in + 1, sx1, cy - r_in + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(sx0, cy + r_in + 1, sx1, cy + r_in + 1, kShadow, cx0, cy0, cx1, cy1);

            c.line_clipped(cx, cy - r_out, cx, cy - r_in, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(cx, cy + r_in, cx, cy + r_out, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(sx0, cy - r_in, sx1, cy - r_in, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(sx0, cy + r_in, sx1, cy + r_in, palette::kLedGreen, cx0, cy0, cx1, cy1);
        } else {
            const float roll_clamped = std::clamp(st.level_roll_deg, -60.0f, 60.0f);
            const float rad = roll_clamped * (3.14159265f / 180.0f);
            const float ca = std::cos(rad);
            const float sa = std::sin(rad);
            // Lens pitched up (+pitch) shifts the real horizon toward ground (+x for CW, -x for CCW).
            const float p_dx = std::clamp(st.level_pitch_deg * 0.85f, -20.0f, 20.0f) *
                               static_cast<float>(st.level_portrait > 0 ? 1 : -1);

            const int tx0 = cx + static_cast<int>(std::lround(p_dx - static_cast<float>(r_out) * sa));
            const int ty0 = cy + static_cast<int>(std::lround(-static_cast<float>(r_out) * ca));
            const int tx1 = cx + static_cast<int>(std::lround(p_dx - static_cast<float>(r_in) * sa));
            const int ty1 = cy + static_cast<int>(std::lround(-static_cast<float>(r_in) * ca));

            const int bx0 = cx + static_cast<int>(std::lround(p_dx + static_cast<float>(r_in) * sa));
            const int by0 = cy + static_cast<int>(std::lround(static_cast<float>(r_in) * ca));
            const int bx1 = cx + static_cast<int>(std::lround(p_dx + static_cast<float>(r_out) * sa));
            const int by1 = cy + static_cast<int>(std::lround(static_cast<float>(r_out) * ca));

            shadow_line(tx0, ty0, tx1, ty1, palette::kPaper, 1, 0);
            shadow_line(bx0, by0, bx1, by1, palette::kPaper, 1, 0);
        }
    } else {
        // Scheme E (Landscape) — Open-Center Wide Split Horizon (r = 12..34 px, 24 px clear center)
        const int max_half = std::max(24, static_cast<int>(iw / 2u) - 10);
        const int r_ref = std::min(37, max_half);
        const int r_out = std::min(34, r_ref - 3);
        const int r_in = std::min(12, std::max(6, r_out / 3));
        const uint16_t line_col = locked ? palette::kLedGreen : palette::kPaper;

        // Fixed outer '+' reference brackets at cx +- r_ref (shadows before foreground)
        for (int side : {-1, 1}) {
            const int rx = cx + side * r_ref;
            c.line_clipped(rx - 2, cy + 1, rx + 2, cy + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(rx + 1, cy - 3, rx + 1, cy + 3, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(rx - 2, cy, rx + 2, cy, line_col, cx0, cy0, cx1, cy1);
            c.line_clipped(rx, cy - 3, rx, cy + 3, line_col, cx0, cy0, cx1, cy1);
        }

        if (locked) {
            // Dead-flat green horizon lock (zero 1-px stair-step jitter) + crisp 2-px inner serifs
            c.line_clipped(cx - r_out, cy + 1, cx - r_in, cy + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + r_in, cy + 1, cx + r_out, cy + 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx - r_in + 1, cy - 2, cx - r_in + 1, cy - 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + r_in + 1, cy - 2, cx + r_in + 1, cy - 1, kShadow, cx0, cy0, cx1, cy1);
            c.line_clipped(cx - r_out, cy, cx - r_in, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + r_in, cy, cx + r_out, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(cx - r_in, cy - 2, cx - r_in, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
            c.line_clipped(cx + r_in, cy - 2, cx + r_in, cy, palette::kLedGreen, cx0, cy0, cx1, cy1);
        } else {
            const float roll_clamped = std::clamp(st.level_roll_deg, -60.0f, 60.0f);
            const float rad = -roll_clamped * (3.14159265f / 180.0f);
            const float ca = std::cos(rad);
            const float sa = std::sin(rad);
            const float p_dy = std::clamp(st.level_pitch_deg * 0.85f, -20.0f, 20.0f);

            const int lx0 = cx + static_cast<int>(std::lround(-static_cast<float>(r_out) * ca));
            const int ly0 = cy + static_cast<int>(std::lround(p_dy - static_cast<float>(r_out) * sa));
            const int lx1 = cx + static_cast<int>(std::lround(-static_cast<float>(r_in) * ca));
            const int ly1 = cy + static_cast<int>(std::lround(p_dy - static_cast<float>(r_in) * sa));

            const int rx0 = cx + static_cast<int>(std::lround(static_cast<float>(r_in) * ca));
            const int ry0 = cy + static_cast<int>(std::lround(p_dy + static_cast<float>(r_in) * sa));
            const int rx1 = cx + static_cast<int>(std::lround(static_cast<float>(r_out) * ca));
            const int ry1 = cy + static_cast<int>(std::lround(p_dy + static_cast<float>(r_out) * sa));

            shadow_line(lx0, ly0, lx1, ly1, palette::kPaper, 0, 1);
            shadow_line(rx0, ry0, rx1, ry1, palette::kPaper, 0, 1);
        }
    }

    // Bottom-right 3x5 micro angle pill tucked beside the lower-right OVF L-bracket
    if (!pill_blocked) {
        char pill[24];
        uint16_t txt_col = palette::kLedAmber;
        uint16_t border_col = palette::kGunmetal;
        if (locked) {
            std::snprintf(pill, sizeof(pill), "LVL 0.0");
            txt_col = palette::kLedGreen;
            border_col = palette::kLedGreen;
        } else if (st.level_overhead) {
            const int xi = static_cast<int>(std::lround(st.level_flat_x_deg));
            const int yi = static_cast<int>(std::lround(st.level_flat_y_deg));
            std::snprintf(pill, sizeof(pill), "X%+d Y%+d", xi, yi);
        } else {
            const int ri = static_cast<int>(std::lround(st.level_roll_deg));
            const int pi = static_cast<int>(std::lround(st.level_pitch_deg));
            std::snprintf(pill, sizeof(pill), "R%+d P%+d", ri, pi);
        }
        const uint32_t pw = Canvas::text3_width(pill) + 8u;
        constexpr uint32_t kPh = 11u;
        if (bracket_right > bracket_leg + pw + 3u && bracket_bottom >= kPh) {
            const uint32_t px = bracket_right - bracket_leg - 3u - pw;
            const uint32_t py = bracket_bottom - kPh;
            if (px >= ix + 4u && py >= clip_y0 && py + kPh <= clip_y1 + 2u) {
                c.blend_rect(px, py, pw, kPh, palette::kPanelTint, 200);
                c.frame_rect(px, py, pw, kPh, border_col);
                c.text3(px + 4u, py + 3u, pill, txt_col);
            }
        }
    }
}

inline void draw_film_carton_card(Canvas &c,
                                  uint32_t x,
                                  uint32_t y,
                                  uint32_t rw,
                                  uint32_t rh,
                                  const FilmCardStyle &st,
                                  std::string_view idx_tag,
                                  std::string_view res_tag) {
    c.bevel_box(x, y, rw, rh, st.body_col, palette::kSilverEdge, palette::kSilverHi, true);
    const uint32_t ix = x + 2u, iy = y + 2u;
    const uint32_t iw = (rw > 4u) ? (rw - 4u) : 0u;
    const uint32_t ih = (rh > 4u) ? (rh - 4u) : 0u;
    if (iw < 16u || ih < 30u) return;

    c.rect(ix, iy, iw, ih, st.body_col);
    c.rect(ix, iy, iw, 12, st.top_col);
    c.rect(ix, iy + 12, iw, 2, st.stripe_col);
    // 35mm sprocket holes across top band
    for (uint32_t sx = ix + 3u; sx + 4u < ix + iw; sx += 8u) {
        c.rect(sx, iy + 2u, 3, 2, palette::kBodyBlack);
    }
    c.text3(ix + 3u, iy + 6u, st.brand, palette::kPaper);

    // Bold 2x simulation code (CC / AC / NN / NC / P4 / VL ...)
    const uint16_t code_col = st.dark_text ? palette::kBodyBlack : palette::kPaper;
    const uint32_t cw = Canvas::text_width(st.code, 2);
    c.text(ix + ((iw > cw) ? (iw - cw) / 2u : 2u), iy + 17u, st.code, code_col, 2);

    // Film stock two-line title
    const uint16_t sub_col = st.dark_text ? pack565(44, 52, 60) : palette::kSilverBody;
    const uint32_t l1w = Canvas::text3_width(st.line1);
    c.text3(ix + ((iw > l1w) ? (iw - l1w) / 2u : 2u), iy + 35u, st.line1, sub_col);
    const uint32_t l2w = Canvas::text3_width(st.line2);
    c.text3(ix + ((iw > l2w) ? (iw - l2w) / 2u : 2u), iy + 42u, st.line2, sub_col);

    // Bottom contrast index + resolution strip
    c.rect(ix, iy + ih - 9u, iw, 9, st.top_col);
    c.text3(ix + 3u, iy + ih - 7u, idx_tag, palette::kPaper);
    const uint32_t rtw = Canvas::text3_width(res_tag);
    c.text3(ix + ((iw > rtw + 3u) ? (iw - rtw - 3u) : 3u), iy + ih - 7u, res_tag, palette::kLedAmber);
}

inline const char *sky_fix_short(int cf) noexcept {
    static constexpr const char *kNames[4] = {"OFF", "L", "M", "H"};
    return kNames[std::clamp(cf, 0, 3)];
}

inline const char *active_size_short(const Settings &s, const UiState &st) noexcept {
    if (st.mode == Mode::Video) {
        static constexpr const char *kV[4] = {"960P", "1080P", "720P", "480P"};
        return kV[std::clamp(s.video, 0, 3)];
    }
    if (st.mode == Mode::Timelapse) return "LAPSE";
    return s.res_preset().label;
}

// Immediate <50 ms Fujifilm retro pixel boot splash painted before libcamera init (AGENTS.md §3.4).
inline void draw_boot_screen(Canvas &c, std::string_view subtitle = "STARTING CAMERA...") {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 18);
    c.rect(6, 6, 6, 6, palette::kFujiRed);
    c.put(7, 7, palette::kFujiRedHi);
    c.text(16, 5, "FILMBOX", palette::kDarkText);
    c.text3(68, 7, "X-ZERO RETRO", palette::kSilverEdge);

    // Centered recessed Sub-LCD boot plate
    const uint32_t bw = std::min<uint32_t>(220u, c.w - 24u);
    const uint32_t bh = 68u;
    const uint32_t bx = (c.w - bw) / 2u;
    const uint32_t by = 48u;
    c.bevel_box(bx, by, bw, bh, pack565(18, 20, 25), palette::kSilverEdge, palette::kSilverHi, true);
    c.rect(bx + 2, by + 2, bw - 4, 2, palette::kFujiRed);

    const uint32_t tw = Canvas::text_width(subtitle);
    c.text(bx + ((bw > tw) ? (bw - tw) / 2u : 8u), by + 22u, subtitle, palette::kPaper);
    const std::string_view sub2 = "25FPS OVF  /  8MP FULL-RES LUT";
    const uint32_t t2w = Canvas::text3_width(sub2);
    c.text3(bx + ((bw > t2w) ? (bw - t2w) / 2u : 8u), by + 44u, sub2, palette::kLedAmber);

    c.rect(0, c.h - 14u, c.w, 14, pack565(14, 16, 20));
    c.rect(0, c.h - 14u, c.w, 1, palette::kGunmetal);
    c.text3(8, c.h - 9u, "FILMBOX NATIVE 1.0  /  CARDPUTER ZERO", palette::kMuted);
}

// OPTION C (DEFAULT) — X-Pro3 Hidden Sub-LCD (Left Film Carton + Knurled Thumb Dial + Right Viewfinder)
inline void draw_live_ui_option_c(Canvas &c,
                                  const Settings &s,
                                  const UiState &st,
                                  const uint8_t *frame_rgb,
                                  uint32_t fw,
                                  uint32_t fh,
                                  bool frame_bgr) {
    // 1. Slim brushed silver X-Pro3 top-plate (16 px)
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, st.recording ? palette::kFujiRedHi : palette::kFujiRed);
    c.put(6, 6, palette::kFujiRedHi);
    c.text(14, 4, "FILMBOX", palette::kDarkText);
    c.text3(58, 6, "X-ZERO", palette::kSilverEdge);

    // Top-deck recessed mechanical 36-frame exposure counter + Quartz DATE + Ultra HDR pills
    const uint32_t rx = (c.w > 124u) ? (c.w - 124u) : 100u;
    if (rx >= 192u) {
        c.bevel_box(84, 2, 42, 11, pack565(18, 20, 24), palette::kSilverEdge, palette::kSilverHi, true);
        char exp_s[24];
        const unsigned cur_exp = static_cast<unsigned>(std::clamp(s.roll_exp, 0, kRollCapacity));
        std::snprintf(exp_s, sizeof(exp_s), "EXP %02u/36", cur_exp);
        const uint16_t exp_col = (cur_exp >= 33u) ? palette::kFujiRedHi : palette::kLedAmber;
        const uint32_t ew = Canvas::text3_width(exp_s);
        c.text3(84u + ((42u > ew) ? (42u - ew) / 2u : 2u), 5, exp_s, exp_col);

        c.bevel_box(129, 2, 27, 11, pack565(18, 20, 24), palette::kSilverEdge, palette::kSilverHi, true);
        const uint16_t dt_col = s.date_stamp ? palette::kQuartzOrange : palette::kGunmetal;
        c.rect(132, 6, 3, 3, dt_col);
        c.text3(137, 5, "DATE", dt_col);

        c.bevel_box(159, 2, 23, 11, pack565(18, 20, 24), palette::kSilverEdge, palette::kSilverHi, true);
        const uint16_t hdr_col = s.ultra_hdr ? palette::kLedGreen : palette::kGunmetal;
        c.rect(162, 6, 3, 3, hdr_col);
        c.text3(167, 5, "HDR", hdr_col);
    }

    // Top-right recessed telemetry strip
    c.bevel_box(rx, 2, 120, 11, pack565(22, 25, 30), palette::kSilverEdge, palette::kSilverHi, true);
    if (st.recording) {
        int ts = static_cast<int>(st.rec_sec);
        char rb[32];
        std::snprintf(rb, sizeof(rb), "REC %02d:%02d %s", ts / 60, ts % 60, st.rec_audio ? "MIC" : "MUTE");
        c.rect(rx + 4, 5, 4, 5, palette::kFujiRed);
        c.text3(rx + 11, 5, rb, palette::kFujiRedHi);
    } else if (st.lapsing) {
        char lb[32];
        std::snprintf(lb, sizeof(lb), "LAPSE %uF  %dS", static_cast<unsigned>(st.lapse_frames), st.lapse_next_sec);
        c.text3(rx + 5, 5, lb, palette::kLedAmber);
    } else {
        const char *mode_lbl = kModeNames[static_cast<size_t>(st.mode)];
        c.text3(rx + 4, 5, mode_lbl, palette::kFujiRedHi);
        c.rect(rx + 28, 4, 1, 7, palette::kGunmetal);
        c.text3(rx + 32, 5, active_size_short(s, st), palette::kPaper);
        c.rect(rx + 56, 4, 1, 7, palette::kGunmetal);
        char zb[12];
        std::snprintf(zb, sizeof(zb), "%.1fX", s.zoom);
        c.text3(rx + 60, 5, zb, palette::kLedAmber);
        c.rect(rx + 82, 4, 1, 7, palette::kGunmetal);
        char fb_s[12];
        std::snprintf(fb_s, sizeof(fb_s), "%dFPS", static_cast<int>(st.fps + 0.5));
        c.text3(rx + 86, 5, fb_s, palette::kLedGreen);
    }

    // 2. Dark vulcanite leatherette body shell
    c.leatherette(0, 16, c.w, c.h - 16u);

    // 3. Left column (78 px): X-Pro3 Sub-LCD Film Box + Knurled Wheel + Telemetry + Gallery + Red Shutter
    const uint32_t lx = 6u;
    const FilmCardStyle card = film_card_style(s.filter);
    char idx_tag[16];
    std::snprintf(idx_tag, sizeof(idx_tag), "%02u/%02u",
                  static_cast<unsigned>(st.filter_idx + 1u),
                  static_cast<unsigned>(std::max<size_t>(1u, st.filter_count)));
    draw_film_carton_card(c, lx, 21, 66, 66, card, idx_tag, active_size_short(s, st));

    // Horizontal knurled silver thumb wheel (teeth scroll physically with filter_idx!)
    c.text3(lx + 1, 92, "<", palette::kSilverBody);
    c.knurled_bar(lx + 8, 90, 50, 10, static_cast<int>(st.filter_idx));
    c.rect(lx + 32, 89, 2, 12, palette::kFujiRed);
    c.text3(lx + 61, 92, ">", palette::kSilverBody);

    // Compact status mini-row (Sky fix + Engine / Mic)
    c.bevel_box(lx, 105, 66, 14, pack565(16, 18, 22), palette::kBodyBlack, palette::kGunmetal, true);
    if (st.mode == Mode::Video) {
        c.text3(lx + 4, 110, s.sound ? "MIC:ON" : "MUTE", s.sound ? palette::kLedGreen : palette::kMuted);
        c.rect(lx + 36, 107, 1, 10, palette::kGunmetal);
        c.text3(lx + 40, 110, "H264", palette::kLedAmber);
    } else {
        std::string sky = std::string("SKY:") + sky_fix_short(s.colour_fix);
        c.text3(lx + 4, 110, sky, palette::kLedAmber);
        c.rect(lx + 35, 107, 1, 10, palette::kGunmetal);
        c.text3(lx + 39, 110, st.active_engine, palette::kLedGreen);
    }

    // Silver-trimmed 9 GALLERY button
    c.bevel_box(lx, 123, 66, 15, palette::kCharcoal, palette::kSilverDark, palette::kBodyBlack);
    c.text3(lx + 11, 128, "9 GALLERY", palette::kPaper);

    // Iconic Fujifilm crimson soft-release shutter button
    uint16_t btn_fill = palette::kFujiRed;
    uint16_t btn_hi = palette::kFujiRedHi;
    uint16_t btn_lo = palette::kFujiRedDk;
    const char *btn_lbl = "6 SHT";
    if (st.recording) {
        btn_lbl = "6 STP";
    } else if (st.lapsing) {
        btn_fill = pack565(186, 128, 34);
        btn_hi = palette::kLedAmber;
        btn_lo = pack565(110, 74, 18);
        btn_lbl = "6 STP";
    } else if (st.shutter_pressed) {
        btn_fill = pack565(176, 28, 26);
        btn_hi = palette::kFujiRed;
        btn_lo = pack565(92, 14, 14);
        btn_lbl = "SNAP!";
    } else if (st.busy) {
        btn_fill = pack565(168, 114, 30);
        btn_hi = palette::kLedAmber;
        btn_lo = pack565(96, 64, 16);
        btn_lbl = "FILM";
    } else if (st.mode == Mode::Video) {
        btn_lbl = "6 REC";
    } else if (st.mode == Mode::Timelapse) {
        btn_lbl = "6 LAP";
    }
    const uint32_t press_dy = st.shutter_pressed ? 1u : 0u;
    c.bevel_box(lx, 142, 66, 21, btn_fill, btn_hi, btn_lo, st.shutter_pressed);
    c.rect(lx + 7, 149 + press_dy, 6, 6, palette::kPaper);
    c.rect(lx + 8, 150 + press_dy, 4, 4, btn_fill);
    c.text(lx + 18, 149 + press_dy, btn_lbl, palette::kPaper);

    // 4. Right recessed viewfinder window (236 x 130)
    const uint32_t vx = 79u, vy = 21u;
    const uint32_t vw = (c.w > vx + 5u) ? (c.w - vx - 5u) : 100u;
    const uint32_t vh = (c.h > vy + 19u) ? (c.h - vy - 19u) : 80u;
    c.frame_rect(vx - 1, vy - 1, vw + 2, vh + 2, palette::kSilverDark);
    c.frame_rect(vx - 2, vy - 2, vw + 4, vh + 4, palette::kBodyBlack);
    uint32_t ix = vx, iy = vy, iw = vw, ih = vh;
    const bool use_fit = (s.view_framing != "wide" && !st.recording);
    if (frame_rgb && fw > 0 && fh > 0) {
        if (use_fit) {
            c.blit_rgb_fit(vx, vy, vw, vh, frame_rgb, fw, fh, frame_bgr, pack565(10, 12, 15), &ix, &iy, &iw, &ih);
            if (ix > vx) c.rect(ix - 1u, iy, 1u, ih, palette::kGunmetal);
            if (ix + iw < vx + vw) c.rect(ix + iw, iy, 1u, ih, palette::kGunmetal);
        } else {
            c.blit_rgb_rect(vx, vy, vw, vh, frame_rgb, fw, fh, frame_bgr);
        }
    } else {
        c.rect(vx, vy, vw, vh, pack565(14, 16, 20));
        c.text(vx + 16, vy + vh / 2u - 4u, "STARTING CAMERA", palette::kMuted);
    }
    if (iw > 24u && ih > 20u) {
        draw_ovf_brackets(c, ix + 8u, iy + 8u, iw - 16u, ih - 16u, palette::kPaper, 8);
    }
    if (s.level_guide && st.level_valid && !st.hide_level_overlay && frame_rgb && iw > 56u && ih > 40u) {
        const bool toast_vis = (!st.status.empty() && st.status != "READY");
        draw_level_overlay(c, st, ix, iy, iw, ih,
                           iy + 2u, iy + ih - 2u,
                           ix + iw - 8u, iy + ih - 8u, 8u,
                           toast_vis);
    }

    // Live REC tally pill or Fujifilm EV/WB recipe pill inside viewfinder top-left
    if (st.recording) {
        c.blend_rect(vx + 4, vy + 4, 62, 11, palette::kPanelTint, 195);
        c.rect(vx + 7, vy + 7, 4, 5, palette::kFujiRed);
        unsigned ts = static_cast<unsigned>(std::max(0.0, st.rec_sec));
        char rb[32];
        std::snprintf(rb, sizeof(rb), "REC %02u:%02u", (ts / 60u) % 100u, ts % 60u);
        c.text3(vx + 14, vy + 7, rb, palette::kFujiRedHi);
    } else if (std::abs(s.ev) >= 0.05 || s.wb_mode != 0 || s.wb_shift_r != 0 || s.wb_shift_b != 0) {
        std::string rec_tag;
        if (std::abs(s.ev) >= 0.05) rec_tag += "EV" + format_ev_value(s.ev);
        if (s.wb_mode != 0) {
            if (!rec_tag.empty()) rec_tag += " ";
            rec_tag += kWbModeShort[static_cast<size_t>(std::clamp(s.wb_mode, 0, static_cast<int>(kWbModeShort.size()) - 1))];
        }
        if (s.wb_shift_r != 0 || s.wb_shift_b != 0) {
            if (!rec_tag.empty()) rec_tag += " ";
            rec_tag += format_wb_shift_axis(s.wb_shift_r, 'R') + "/" + format_wb_shift_axis(s.wb_shift_b, 'B');
        }
        const uint32_t rw = std::min<uint32_t>(vw - 8u, Canvas::text3_width(rec_tag) + 10u);
        c.blend_rect(vx + 4, vy + 4, rw, 11, palette::kPanelTint, 190);
        c.frame_rect(vx + 4, vy + 4, rw, 11, palette::kGunmetal);
        c.text3(vx + 9, vy + 7, rec_tag, palette::kLedAmber);
    }

    // Transient status toast inside bottom of viewfinder
    if (!st.status.empty() && st.status != "READY") {
        c.blend_rect(vx + 4, vy + vh - 17u, vw - 8u, 13, palette::kPanelTint, 215);
        c.frame_rect(vx + 4, vy + vh - 17u, vw - 8u, 13,
                     st.status_error ? palette::kFujiRed : palette::kSilverDark);
        c.text3(vx + 8, vy + vh - 13u, st.status.substr(0, 44),
                st.status_error ? palette::kFujiRedHi : palette::kPaper);
    }

    // 5. Bottom key-hint strip under viewfinder (15 px)
    c.rect(78, c.h - 15u, c.w - 78u, 15, pack565(14, 16, 20));
    c.rect(78, c.h - 15u, c.w - 78u, 1, palette::kGunmetal);
    const char *hint = ", / FILM  5 LUT  S SET  T OVF  W QR  H";
    if (st.recording) hint = "6 / ENTER STOP VIDEO RECORDING";
    else if (st.lapsing) hint = "6 / ENTER FINISH TIMELAPSE MP4";
    else if (st.mode == Mode::Video) hint = "6 REC  7 RES  8 MIC  S SET  T OVF  H";
    c.text3(83, c.h - 10u, hint, palette::kMuted);
}

// OPTION B (PRESS T) — X100 Full-Screen OVF (4:3 Full-FOV or Wide Fill + Corner Silver Dial)
inline void draw_live_ui_option_b(Canvas &c,
                                  const Settings &s,
                                  const UiState &st,
                                  const uint8_t *frame_rgb,
                                  uint32_t fw,
                                  uint32_t fh,
                                  bool frame_bgr) {
    // 1. Live viewfinder across 320x170: true un-zoomed 4:3 full-FOV (226x170 1:1 centered) or wide fill
    uint32_t ix = 0u, iy = 0u, iw = c.w, ih = c.h;
    const bool use_fit = (s.view_framing != "wide" && !st.recording);
    if (frame_rgb && fw > 0 && fh > 0) {
        if (use_fit) {
            c.blit_rgb_fit(0u, 0u, c.w, c.h, frame_rgb, fw, fh, frame_bgr, pack565(10, 11, 14), &ix, &iy, &iw, &ih);
            if (ix > 0u) c.rect(ix - 1u, iy, 1u, ih, palette::kGunmetal);
            if (ix + iw < c.w) c.rect(ix + iw, iy, 1u, ih, palette::kGunmetal);
        } else {
            c.fill_rgb(frame_rgb, fw, fh, fw * 3u, frame_bgr);
        }
    } else {
        c.clear(palette::kBodyBlack);
        c.text(20, c.h / 2u - 4u, "STARTING CAMERA", palette::kMuted);
    }

    // 2. Delicate X100 OVF brightline frame hugging the actual captured FOV
    const uint32_t bx = (iw > 24u) ? (ix + 8u) : 12u;
    const uint32_t bw = (iw > 24u) ? (iw - 16u) : (c.w - 24u);
    draw_ovf_brackets(c, bx, 26u, bw, c.h - 52u, palette::kPaper, 9);
    if (s.level_guide && st.level_valid && !st.hide_level_overlay && frame_rgb && bw > 56u && c.h > 88u) {
        const bool toast_vis = (!st.status.empty() && st.status != "READY");
        draw_level_overlay(c, st, bx, 26u, bw, c.h - 52u,
                           24u, c.h - 22u,
                           bx + bw, c.h - 26u, 9u,
                           toast_vis);
    }

    // 3. Seamless edge-to-edge Fujifilm X100 top-deck HUD bar mating cleanly into the corner silver dial
    const int cx = static_cast<int>(c.w) - 1;
    const int cy = 1;
    constexpr float kR = 44.0f;
    constexpr uint32_t kTopBarH = 22u;

    // Draw translucent obsidian top bar strictly outside the corner dial circle (zero double-blend seam!)
    for (uint32_t y = 0; y < kTopBarH; ++y) {
        const float dy = static_cast<float>(static_cast<int>(y) - cy);
        for (uint32_t x = 0; x < c.w; ++x) {
            const float dx = static_cast<float>(static_cast<int>(x) - cx);
            if (dx * dx + dy * dy > (kR + 0.5f) * (kR + 0.5f)) {
                if (y == 0u) {
                    c.put(x, y, palette::kSilverBody);
                } else if (y == kTopBarH - 1u) {
                    c.put(x, y, palette::kSilverEdge);
                } else if (y == kTopBarH - 2u) {
                    c.put(x, y, palette::kSilverMid);
                } else {
                    c.blend_put(x, y, palette::kPanelTint, 200);
                }
            }
        }
    }

    // Top-left anodized silver Film Simulation canister badge seated flush inside top deck
    const FilmCardStyle card = film_card_style(s.filter);
    c.bevel_box(3, 3, 24, 16, palette::kSilverBody, palette::kSilverHi, palette::kSilverEdge);
    c.rect(4, 4, 22, 3, card.stripe_col);
    const uint32_t cw = Canvas::text_width(card.code);
    c.text(3u + ((24u > cw) ? (24u - cw) / 2u : 2u), 9, card.code, palette::kBodyBlack);

    // Row 1 (y = 4, crisp 5x7): Film simulation title on left + live EV/WB recipe badge tucked beside the dial!
    std::string flbl = format_filter_label(s.filter);
    if (flbl.size() > 20) flbl.resize(20);
    c.text(32, 4, flbl, palette::kPaper);

    std::string top_recipe;
    uint16_t top_recipe_col = palette::kMuted;
    if (std::abs(s.ev) >= 0.05) {
        top_recipe = "EV" + format_ev_value(s.ev);
        top_recipe_col = palette::kLedAmber;
    }
    if (s.wb_mode != 0) {
        if (!top_recipe.empty()) top_recipe += " ";
        top_recipe += kWbModeShort[static_cast<size_t>(std::clamp(s.wb_mode, 0, static_cast<int>(kWbModeShort.size()) - 1))];
        top_recipe_col = palette::kLedAmber;
    } else if (top_recipe.empty() && (s.wb_shift_r != 0 || s.wb_shift_b != 0)) {
        top_recipe = format_wb_shift_axis(s.wb_shift_r, 'R') + "/" + format_wb_shift_axis(s.wb_shift_b, 'B');
        top_recipe_col = palette::kLedAmber;
    } else if (top_recipe.empty()) {
        top_recipe = "EV0.0";
    }
    const uint32_t trw = Canvas::text3_width(top_recipe);
    const uint32_t dial_left = (c.w > 54u) ? (c.w - 54u) : 200u;
    if (dial_left > trw + 152u) {
        c.text3(dial_left - trw, 5, top_recipe, top_recipe_col);
    }

    // Row 2 (y = 13, crisp 3x5): Film idx + 36-exp counter + DATE/HDR LED pills + H:KEYS hint
    char sub[32];
    const unsigned cur_exp = static_cast<unsigned>(std::clamp(s.roll_exp, 0, kRollCapacity));
    std::snprintf(sub, sizeof(sub), "%02u/%02u",
                  static_cast<unsigned>(st.filter_idx + 1u),
                  static_cast<unsigned>(std::max<size_t>(1u, st.filter_count)));
    c.text3(32, 13, sub, palette::kSilverMid);
    char exp_s[24];
    std::snprintf(exp_s, sizeof(exp_s), "EXP %02u/36", cur_exp);
    c.text3(60, 13, exp_s, (cur_exp >= 33u) ? palette::kFujiRedHi : palette::kLedAmber);

    const uint16_t dt_col = s.date_stamp ? palette::kQuartzOrange : palette::kGunmetal;
    c.rect(104, 14, 3, 3, dt_col);
    c.text3(109, 13, "DATE", dt_col);

    const uint16_t hdr_col = s.ultra_hdr ? palette::kLedGreen : palette::kGunmetal;
    c.rect(134, 14, 3, 3, hdr_col);
    c.text3(139, 13, "HDR", hdr_col);

    if (dial_left > 196u) {
        c.text3(dial_left - 24u, 13, "H:KEYS", palette::kSilverMid);
    }

    // 4. Top-right quarter-arc knurled silver mechanical dial seamlessly anchored to the top deck
    const int y_end = std::min<int>(static_cast<int>(c.h), 48);
    const int x_beg = std::max<int>(0, static_cast<int>(c.w) - 48);
    const int dial_phase = static_cast<int>(st.filter_idx) & 1;
    for (int y = 0; y < y_end; ++y) {
        for (int x = x_beg; x < static_cast<int>(c.w); ++x) {
            float dx = static_cast<float>(x - cx);
            float dy = static_cast<float>(y - cy);
            float d = std::sqrt(dx * dx + dy * dy);
            if (d <= kR + 0.5f) {
                if (d >= kR - 3.2f) {
                    float ang = std::atan2(dy, dx);
                    int tooth = (static_cast<int>(std::lround((ang + 3.1415926f) / 6.2831853f * 48.0f)) + dial_phase) & 1;
                    uint16_t col = (d >= kR - 0.3f) ? palette::kBodyBlack
                                                    : (tooth ? palette::kSilverHi : palette::kSilverDark);
                    c.put(static_cast<uint32_t>(x), static_cast<uint32_t>(y), col);
                } else if (d >= kR - 4.8f) {
                    c.put(static_cast<uint32_t>(x), static_cast<uint32_t>(y), palette::kSilverBody);
                } else {
                    c.blend_put(static_cast<uint32_t>(x), static_cast<uint32_t>(y), palette::kBarTint, 244);
                }
            }
        }
    }
    // Red index triangle seated flush on top deck pointing right into the knurled dial teeth
    c.rect(c.w - 49u, 5, 3, 5, palette::kFujiRed);
    c.put(c.w - 46u, 7, palette::kFujiRedHi);
    if (st.recording) {
        unsigned ts = static_cast<unsigned>(std::max(0.0, st.rec_sec));
        char rb[32];
        std::snprintf(rb, sizeof(rb), "%02u:%02u", (ts / 60u) % 100u, ts % 60u);
        c.text3(c.w - 31u, 6, "REC", palette::kFujiRedHi);
        c.text(c.w - 34u, 14, rb, palette::kPaper);
        c.text3(c.w - 26u, 24, st.rec_audio ? "MIC" : "MUTE", palette::kLedAmber);
    } else if (st.lapsing) {
        char lb[16];
        std::snprintf(lb, sizeof(lb), "%uF", static_cast<unsigned>(st.lapse_frames));
        c.text3(c.w - 33u, 6, "LAPSE", palette::kLedAmber);
        c.text(c.w - 28u, 14, lb, palette::kPaper);
        c.text3(c.w - 26u, 24, std::to_string(st.lapse_next_sec) + "S", palette::kPaper);
    } else {
        c.text3(c.w - 33u, 6, kModeNames[static_cast<size_t>(st.mode)], palette::kFujiRedHi);
        c.text(c.w - 31u, 14, active_size_short(s, st), palette::kPaper);
        char zb[12];
        std::snprintf(zb, sizeof(zb), "%.1fX", s.zoom);
        c.text3(c.w - 24u, 24, zb, palette::kLedAmber);
    }

    // Transient status toast above bottom LED bar (crisp 5x7 font)
    if (!st.status.empty() && st.status != "READY") {
        c.blend_rect(8, c.h - 37u, c.w - 16u, 15, palette::kPanelTint, 220);
        c.frame_rect(8, c.h - 37u, c.w - 16u, 15,
                     st.status_error ? palette::kFujiRed : palette::kSilverDark);
        c.text(12, c.h - 33u, st.status.substr(0, 48),
               st.status_error ? palette::kFujiRedHi : palette::kPaper);
    }

    // 5. Bottom rangefinder LED bar (20 px translucent obsidian + crisp 5x7 font for easy LCD legibility)
    const uint32_t bar_y = c.h - 20u;
    c.blend_rect(0, bar_y, c.w, 20, palette::kHintTint, 210);
    c.rect(0, bar_y, c.w, 1, palette::kSilverBody);
    c.rect(0, bar_y + 1, c.w, 1, palette::kSilverEdge);

    // Red shutter pill on left (5x7 bold text)
    const char *sh_txt = st.recording ? "6 STP" : (st.lapsing ? "6 STP" : (st.busy ? "WAIT" : (st.mode == Mode::Video ? "6 REC" : "6 SHT")));
    c.bevel_box(4, bar_y + 4, 42, 13, palette::kFujiRed, palette::kFujiRedHi, palette::kFujiRedDk);
    const uint32_t shw = Canvas::text_width(sh_txt);
    c.text(4u + ((42u > shw) ? (42u - shw) / 2u : 2u), bar_y + 7, sh_txt, palette::kPaper);

    // Crisp 5x7 OVF LED telemetry readouts (dynamic spacing prevents overlap on any preset)
    uint32_t tx = 51u;
    auto put_seg = [&](std::string_view txt, uint16_t col, bool sep) {
        if (sep) {
            c.rect(tx, bar_y + 6, 1, 9, palette::kGunmetal);
            tx += 5u;
        }
        c.text(tx, bar_y + 7, txt, col);
        tx += Canvas::text_width(txt) + 5u;
    };

    put_seg(active_size_short(s, st), palette::kPaper, false);
    char zb[12];
    std::snprintf(zb, sizeof(zb), "%.1fX", s.zoom);
    put_seg(zb, palette::kLedAmber, true);
    char fps_s[12];
    std::snprintf(fps_s, sizeof(fps_s), "%dFPS", static_cast<int>(st.fps + 0.5));
    put_seg(fps_s, palette::kLedGreen, true);
    put_seg(st.active_engine, palette::kLedGreen, true);

    // Right-aligned crisp 5x7 key hints
    const std::string_view hints = "5:LUT S:SET 9:GAL T";
    const uint32_t hw = Canvas::text_width(hints);
    if (tx + hw + 4u <= c.w) {
        c.text(c.w - hw - 4u, bar_y + 7, hints, palette::kPaper);
    } else if (tx + 36u < c.w) {
        const std::string_view sh = "5LUT S:SET T";
        const uint32_t sh2 = Canvas::text_width(sh);
        if (tx + sh2 + 4u <= c.w) c.text(c.w - sh2 - 4u, bar_y + 7, sh, palette::kPaper);
    }
}

inline void draw_live_ui(Canvas &c,
                         const Settings &s,
                         const UiState &st,
                         const uint8_t *frame_rgb,
                         uint32_t fw,
                         uint32_t fh,
                         bool frame_bgr = false) {
    if (s.ui_view == "ovf") {
        draw_live_ui_option_b(c, s, st, frame_rgb, fw, fh, frame_bgr);
    } else {
        draw_live_ui_option_c(c, s, st, frame_rgb, fw, fh, frame_bgr);
    }
}

namespace ritual_detail {

// Draw top & bottom 35mm perforated film rebate bars inside `vr` with optional horizontal sprocket scroll.
inline void draw_35mm_rebates(Canvas &c,
                              const ViewRect &vr,
                              const FilmCardStyle &card,
                              int roll_num,
                              int frame_num,
                              int sprocket_shift_px = 0,
                              uint32_t rebate_h = 13u) {
    if (vr.w < 40u || vr.h < rebate_h * 2u + 16u) return;
    static constexpr uint16_t kFilmBase = pack565(12, 11, 10);
    static constexpr uint16_t kHoleFill = pack565(46, 48, 54);
    static constexpr uint16_t kHoleHi   = pack565(94, 98, 108);
    static constexpr uint16_t kRebateGold = pack565(228, 162, 54);

    // Top & bottom jet-black 35mm film base edges
    c.rect(vr.x, vr.y, vr.w, rebate_h, kFilmBase);
    c.rect(vr.x, vr.y + vr.h - rebate_h, vr.w, rebate_h, kFilmBase);
    c.rect(vr.x, vr.y + rebate_h, vr.w, 1, pack565(38, 34, 28));
    c.rect(vr.x, vr.y + vr.h - rebate_h - 1u, vr.w, 1, pack565(38, 34, 28));

    // Scrolling 35mm sprocket perforations along top & bottom edges
    constexpr int kPitch = 14;
    int off = sprocket_shift_px % kPitch;
    if (off < 0) off += kPitch;
    for (int sx = -off; sx < static_cast<int>(vr.w); sx += kPitch) {
        const int x0 = static_cast<int>(vr.x) + sx + 2;
        const int x1 = x0 + 6;
        const int cl0 = std::max<int>(static_cast<int>(vr.x), x0);
        const int cl1 = std::min<int>(static_cast<int>(vr.x + vr.w), x1);
        if (cl1 <= cl0) continue;
        const uint32_t hw = static_cast<uint32_t>(cl1 - cl0);
        // Top perforation (y+2..y+5)
        c.rect(static_cast<uint32_t>(cl0), vr.y + 2u, hw, 4u, kHoleFill);
        c.rect(static_cast<uint32_t>(cl0), vr.y + 2u, hw, 1u, kHoleHi);
        // Bottom perforation (y+h-6..y+h-3)
        c.rect(static_cast<uint32_t>(cl0), vr.y + vr.h - 6u, hw, 4u, kHoleFill);
        c.rect(static_cast<uint32_t>(cl0), vr.y + vr.h - 6u, hw, 1u, kHoleHi);
    }

    // Authentic amber edge markings with crisp 2-px clearance from sprocket rows
    char top_mark[40];
    std::snprintf(top_mark, sizeof(top_mark), "%s 35MM  R%02u",
                  card.brand.substr(0, 8).c_str(),
                  static_cast<unsigned>(std::clamp(roll_num, 1, 99)));
    c.text3(vr.x + 4u, vr.y + rebate_h - 6u, top_mark, kRebateGold);

    char bot_mark[40];
    std::snprintf(bot_mark, sizeof(bot_mark), "%02uA  %s",
                  static_cast<unsigned>(std::clamp(frame_num, 1, kRollCapacity)),
                  card.code.c_str());
    const uint32_t bmw = Canvas::text3_width(bot_mark);
    if (vr.w > bmw + 8u) {
        c.text3(vr.x + vr.w - bmw - 4u, vr.y + vr.h - rebate_h + 1u, bot_mark, kRebateGold);
    }
}

// Blit a clipped horizontal slice of an RGB888 frame (aspect-fill into `gate`) shifted by `dx_px`.
inline void blit_shifted_rgb(Canvas &c,
                             uint32_t gx,
                             uint32_t gy,
                             uint32_t gw,
                             uint32_t gh,
                             int dx_px,
                             const uint8_t *src,
                             uint32_t sw,
                             uint32_t sh,
                             bool bgr) {
    if (!src || sw == 0 || sh == 0 || gw == 0 || gh == 0) return;
    int dst_x0 = static_cast<int>(gx) + dx_px;
    int dst_x1 = dst_x0 + static_cast<int>(gw);
    int vis_x0 = std::max<int>(static_cast<int>(gx), dst_x0);
    int vis_x1 = std::min<int>(static_cast<int>(gx + gw), dst_x1);
    if (vis_x1 <= vis_x0) return;

    uint32_t crop_w = sw;
    uint32_t crop_h = sh;
    if (static_cast<uint64_t>(sw) * gh > static_cast<uint64_t>(sh) * gw) {
        crop_w = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sh) * gw / gh));
    } else {
        crop_h = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(sw) * gh / gw));
    }
    const uint32_t ox = (sw - crop_w) / 2u;
    const uint32_t oy = (sh - crop_h) / 2u;

    for (uint32_t y = 0; y < gh; ++y) {
        const uint32_t sy = oy + static_cast<uint32_t>(static_cast<uint64_t>(y) * crop_h / gh);
        const uint8_t *srow = src + static_cast<size_t>(sy) * sw * 3u;
        uint16_t *drow = c.pixels.data() + static_cast<size_t>(gy + y) * c.w;
        for (int x = vis_x0; x < vis_x1; ++x) {
            uint32_t local_x = static_cast<uint32_t>(x - dst_x0);
            uint32_t sx = ox + static_cast<uint32_t>(static_cast<uint64_t>(local_x) * crop_w / gw);
            const uint8_t *p = srow + sx * 3u;
            drow[x] = bgr ? pack565(p[2], p[1], p[0]) : pack565(p[0], p[1], p[2]);
        }
    }
}

}  // namespace ritual_detail

// 1. Focal-plane mechanical shutter curtain blink (close_frac in [0.0, 1.0]).
inline void draw_shutter_curtain(Canvas &c,
                                 const Settings &s,
                                 const UiState &st,
                                 const uint8_t *frame_rgb,
                                 uint32_t fw,
                                 uint32_t fh,
                                 bool frame_bgr,
                                 float close_frac) {
    UiState pressed = st;
    pressed.shutter_pressed = true;
    pressed.hide_level_overlay = true;
    pressed.status = "READY";
    draw_live_ui(c, s, pressed, frame_rgb, fw, fh, frame_bgr);

    const ViewRect vr = viewfinder_rect(c, s);
    const float cl = std::clamp(close_frac, 0.0f, 1.0f);
    const uint32_t blade_h = static_cast<uint32_t>(std::lround(static_cast<float>(vr.h) * 0.5f * cl));
    if (blade_h > 0u) {
        c.rect(vr.x, vr.y, vr.w, blade_h, palette::kBodyBlack);
        c.rect(vr.x, vr.y + vr.h - blade_h, vr.w, blade_h, palette::kBodyBlack);
        const uint16_t blade_edge = pack565(84, 90, 100);
        if (blade_h < vr.h / 2u) {
            c.rect(vr.x, vr.y + blade_h - 1u, vr.w, 1u, blade_edge);
            c.rect(vr.x, vr.y + vr.h - blade_h, vr.w, 1u, blade_edge);
        } else {
            // Crisp 1-px center exposure slit glimmer at peak blackout
            c.rect(vr.x, vr.y + vr.h / 2u, vr.w, 1u, pack565(180, 184, 190));
        }
    }
}

// 2. 35mm Darkroom Film Develop animation (runs concurrently while 8MP still + LUT renders!).
inline void draw_film_develop_frame(Canvas &c,
                                    const Settings &s,
                                    const UiState &st,
                                    const uint8_t *frozen_rgb,
                                    uint32_t fw,
                                    uint32_t fh,
                                    bool frozen_bgr,
                                    float progress,
                                    std::string_view phase_label) {
    UiState clean = st;
    clean.busy = true;
    clean.hide_level_overlay = true;
    clean.status = "READY";
    draw_live_ui(c, s, clean, nullptr, 0, 0, false);

    const ViewRect vr = viewfinder_rect(c, s);
    const FilmCardStyle card = film_card_style(s.filter);
    const float p = std::clamp(progress, 0.0f, 1.0f);
    constexpr uint32_t kRebate = 13u;
    const uint32_t gy = vr.y + kRebate + 1u;
    const uint32_t gh = (vr.h > kRebate * 2u + 2u) ? (vr.h - kRebate * 2u - 2u) : vr.h;

    // Blit captured-moment frame into the 35mm gate (respecting 4:3 full-FOV framing)
    if (frozen_rgb && fw > 0 && fh > 0) {
        if (s.view_framing != "wide") {
            c.blit_rgb_fit(vr.x, gy, vr.w, gh, frozen_rgb, fw, fh, frozen_bgr, pack565(14, 12, 11));
        } else {
            c.blit_rgb_rect(vr.x, gy, vr.w, gh, frozen_rgb, fw, fh, frozen_bgr);
        }
    } else {
        c.rect(vr.x, gy, vr.w, gh, pack565(22, 18, 16));
    }

    // Darkroom latent-to-developed chemical sweep rising from bottom to top
    const uint32_t wave_off = static_cast<uint32_t>(std::lround(static_cast<float>(gh) * (1.0f - p)));
    static constexpr Rgb kDarkroomAmber{26, 14, 10};
    static constexpr Rgb kEmulsionWarm{36, 24, 18};
    if (wave_off > 0u) {
        c.blend_rect(vr.x, gy, vr.w, std::min(wave_off, gh), kDarkroomAmber, 205);
    }
    if (wave_off < gh) {
        const uint8_t dev_alpha = static_cast<uint8_t>(std::clamp(static_cast<int>(130.0f * (1.0f - p) + 28.0f), 28, 150));
        c.blend_rect(vr.x, gy + wave_off, vr.w, gh - wave_off, kEmulsionWarm, dev_alpha);
        // Subtle luminous darkroom chemical wave edge
        c.rect(vr.x, gy + wave_off, vr.w, 1u, palette::kLedAmber);
        if (wave_off + 1u < gh) {
            c.blend_rect(vr.x, gy + wave_off + 1u, vr.w, 2u, {246, 186, 68}, 95);
        }
    }

    // Draw crisp 35mm sprocket rebates on top and bottom
    const int next_exp = std::min(kRollCapacity, s.roll_exp + 1);
    ritual_detail::draw_35mm_rebates(c, vr, card, s.roll_number, next_exp, 0, kRebate);

    // Compact darkroom progress pill near bottom of film gate
    const uint32_t pw = std::min<uint32_t>(vr.w - 16u, 148u);
    const uint32_t ph = 18u;
    const uint32_t px = vr.x + (vr.w - pw) / 2u;
    const uint32_t py = gy + gh - ph - 4u;
    c.blend_rect(px, py, pw, ph, {12, 12, 14}, 215);
    c.frame_rect(px, py, pw, ph, palette::kSilverDark);
    c.rect(px + 3, py + 4, 3, 3, palette::kFujiRedHi);
    c.text3(px + 9, py + 3, phase_label, palette::kPaper);
    // Film progress track
    const uint32_t tw = pw - 8u;
    c.rect(px + 4, py + 11, tw, 3, pack565(42, 44, 50));
    const uint32_t fw_bar = static_cast<uint32_t>(std::lround(static_cast<float>(tw) * p));
    if (fw_bar > 0u) {
        c.rect(px + 4, py + 11, fw_bar, 3, palette::kLedAmber);
        c.rect(px + 4, py + 11, fw_bar, 1, palette::kPaper);
    }
}

// 3. 35mm Film Advance horizontal wind slide (slides old film strip left, reveals developed 8MP shot).
inline void draw_film_advance_slide(Canvas &c,
                                    const Settings &s,
                                    const UiState &st,
                                    const uint8_t *old_rgb,
                                    uint32_t ow,
                                    uint32_t oh,
                                    bool old_bgr,
                                    const uint8_t *new_rgb,
                                    uint32_t nw,
                                    uint32_t nh,
                                    float slide_t) {
    UiState clean = st;
    clean.busy = true;
    clean.hide_level_overlay = true;
    clean.status = "READY";
    draw_live_ui(c, s, clean, nullptr, 0, 0, false);

    const ViewRect vr = viewfinder_rect(c, s);
    const FilmCardStyle card = film_card_style(s.filter);
    // Ease-out cubic transport motion like a smooth thumb-lever advance
    const float u = 1.0f - std::clamp(slide_t, 0.0f, 1.0f);
    const float ease = 1.0f - u * u * u;
    constexpr uint32_t kRebate = 13u;
    constexpr int kSeptum = 8;
    const uint32_t gy = vr.y + kRebate + 1u;
    const uint32_t gh = (vr.h > kRebate * 2u + 2u) ? (vr.h - kRebate * 2u - 2u) : vr.h;

    const uint32_t frame_w = (s.view_framing != "wide") ? std::min(vr.w, std::max<uint32_t>(16u, (gh * 4u) / 3u)) : vr.w;
    const uint32_t frame_x = vr.x + (vr.w - frame_w) / 2u;
    const int shift = static_cast<int>(std::lround(static_cast<float>(static_cast<int>(frame_w) + kSeptum) * ease));
    c.rect(vr.x, gy, vr.w, gh, palette::kBodyBlack);

    // Outgoing frame sliding left (clipped cleanly inside the 35mm gate)
    ritual_detail::blit_shifted_rgb(c, frame_x, gy, frame_w, gh, -shift, old_rgb, ow, oh, old_bgr);
    // Incoming real developed 8MP photo sliding in from right
    const int new_dx = static_cast<int>(frame_w) + kSeptum - shift;
    ritual_detail::blit_shifted_rgb(c, frame_x, gy, frame_w, gh, new_dx, new_rgb, nw, nh, false);

    // Crisp 35mm black inter-frame septum divider
    const int sep_x = static_cast<int>(frame_x) + static_cast<int>(frame_w) - shift;
    const int s0 = std::max<int>(static_cast<int>(vr.x), sep_x);
    const int s1 = std::min<int>(static_cast<int>(vr.x + vr.w), sep_x + kSeptum);
    if (s1 > s0) {
        c.rect(static_cast<uint32_t>(s0), gy, static_cast<uint32_t>(s1 - s0), gh, pack565(12, 11, 10));
    }

    // Scrolling 35mm sprocket rebates move physically in lockstep with the frame!
    ritual_detail::draw_35mm_rebates(c, vr, card, s.roll_number, std::max(1, s.roll_exp), shift, kRebate);
}

// 4. Quick Review of the real final 8MP developed photo: seamlessly continues the EXACT 35mm
//    film-strip gate from the film-advance slide (zero size pop!) with crisp archival white border.
inline void draw_quick_review(Canvas &c,
                              const Settings &s,
                              const UiState &st,
                              const uint8_t *review_rgb,
                              uint32_t rw,
                              uint32_t rh,
                              std::string_view badge_text) {
    UiState clean = st;
    clean.busy = false;
    clean.hide_level_overlay = true;
    clean.status = "READY";
    draw_live_ui(c, s, clean, nullptr, 0, 0, false);

    const ViewRect vr = viewfinder_rect(c, s);
    const FilmCardStyle card = film_card_style(s.filter);
    constexpr uint32_t kRebate = 13u;
    const uint32_t gy = vr.y + kRebate + 1u;
    const uint32_t gh = (vr.h > kRebate * 2u + 2u) ? (vr.h - kRebate * 2u - 2u) : vr.h;

    c.rect(vr.x, gy, vr.w, gh, pack565(12, 13, 16));
    if (review_rgb && rw > 0 && rh > 0 && vr.w > 12u && gh > 12u) {
        const uint32_t frame_w = (s.view_framing != "wide")
                                     ? std::min(vr.w - 4u, std::max<uint32_t>(16u, (gh * 4u) / 3u))
                                     : (vr.w - 4u);
        const uint32_t frame_h = (gh > 4u) ? (gh - 4u) : gh;
        uint32_t px = vr.x + (vr.w - frame_w) / 2u;
        uint32_t py = gy + 2u;
        uint32_t pw = frame_w;
        uint32_t ph = frame_h;
        c.blit_rgb_fit(px, py, pw, ph, review_rgb, rw, rh, false, pack565(12, 13, 16), &px, &py, &pw, &ph);
        // Crisp 1-px archival silver-white hairline frame around the developed 35mm print
        if (px > vr.x && py > gy && px + pw < vr.x + vr.w && py + ph < gy + gh) {
            c.frame_rect(px - 1u, py - 1u, pw + 2u, ph + 2u, palette::kPaper);
        }
    }

    // Matching 35mm perforated film rebates on top & bottom (continuous with slide!)
    ritual_detail::draw_35mm_rebates(c, vr, card, s.roll_number, std::max(1, s.roll_exp), 0, kRebate);

    // Clean translucent green-dot status pill tucked into the bottom edge of the 35mm gate
    const uint32_t bh = 13u;
    const uint32_t by = gy + gh - bh - 2u;
    const uint32_t bw = std::min<uint32_t>(vr.w - 16u, Canvas::text3_width(badge_text) + 18u);
    const uint32_t bx = vr.x + (vr.w - bw) / 2u;
    c.blend_rect(bx, by, bw, bh, {14, 16, 20}, 210);
    c.frame_rect(bx, by, bw, bh, palette::kSilverMid);
    c.rect(bx + 4u, by + 4u, 4u, 5u, palette::kLedGreen);
    c.text3(bx + 11u, by + 4u, badge_text.substr(0, 44), palette::kPaper);
}

// 5. 36-Exposure Roll Complete Rewind Ceremony overlay inside viewfinder.
inline void draw_roll_rewind_ceremony(Canvas &c,
                                      const Settings &s,
                                      const UiState &st,
                                      int finished_roll,
                                      int disp_exp,
                                      float progress) {
    UiState clean = st;
    clean.busy = true;
    clean.hide_level_overlay = true;
    clean.status = "READY";
    draw_live_ui(c, s, clean, nullptr, 0, 0, false);

    const ViewRect vr = viewfinder_rect(c, s);
    const FilmCardStyle card = film_card_style(s.filter);
    const float p = std::clamp(progress, 0.0f, 1.0f);

    c.rect(vr.x, vr.y, vr.w, vr.h, pack565(14, 16, 20));
    ritual_detail::draw_35mm_rebates(c, vr, card, finished_roll, std::max(1, disp_exp),
                                     -static_cast<int>(p * 180.0f), 13u);

    // Centered brushed-metal canister rewind card
    const uint32_t cw = std::min<uint32_t>(vr.w - 14u, 204u);
    const uint32_t ch = 72u;
    const uint32_t cx = vr.x + (vr.w - cw) / 2u;
    const uint32_t cy = vr.y + (vr.h - ch) / 2u;
    c.bevel_box(cx, cy, cw, ch, pack565(22, 24, 30), palette::kSilverBody, palette::kBodyBlack);
    c.rect(cx + 2, cy + 2, cw - 4, 2, palette::kFujiRed);

    // Pixel 35mm film canister & animated spinning rewind hub on left
    const uint32_t fx = cx + 10u;
    const uint32_t fy = cy + 16u;
    c.bevel_box(fx, fy, 28, 38, card.top_col, palette::kSilverHi, palette::kBodyBlack);
    c.rect(fx + 1, fy + 10, 26, 2, card.stripe_col);
    c.rect(fx + 8, fy - 4, 12, 4, palette::kSilverMid);  // top spool nub
    // Animated rotating cross-spokes inside canister hub
    const uint32_t hx = fx + 14u, hy = fy + 24u;
    c.rect(hx - 6, hy - 6, 13, 13, palette::kBodyBlack);
    const int phase = static_cast<int>(p * 24.0f) & 1;
    if (phase == 0) {
        c.rect(hx - 4, hy, 9, 1, palette::kSilverHi);
        c.rect(hx, hy - 4, 1, 9, palette::kSilverHi);
    } else {
        for (int k = -3; k <= 3; ++k) {
            c.put(static_cast<uint32_t>(static_cast<int>(hx) + k),
                  static_cast<uint32_t>(static_cast<int>(hy) + k), palette::kSilverHi);
            c.put(static_cast<uint32_t>(static_cast<int>(hx) + k),
                  static_cast<uint32_t>(static_cast<int>(hy) - k), palette::kSilverHi);
        }
    }
    c.rect(hx - 1, hy - 1, 3, 3, palette::kFujiRed);

    // Right side: big ticking counter + status text
    const uint32_t tx = fx + 38u;
    char hdr[32];
    if (p < 0.78f) {
        std::snprintf(hdr, sizeof(hdr), "ROLL #%02u COMPLETE", static_cast<unsigned>(std::clamp(finished_roll, 1, 99)));
        c.text3(tx, cy + 12u, hdr, palette::kLedAmber);
        char cnt[16];
        std::snprintf(cnt, sizeof(cnt), "%02u/36", static_cast<unsigned>(std::clamp(disp_exp, 0, kRollCapacity)));
        c.text(tx, cy + 23u, cnt, palette::kPaper, 2);
        c.text3(tx, cy + 44u, "REWINDING 35MM FILM...", palette::kMuted);
    } else {
        std::snprintf(hdr, sizeof(hdr), "ROLL #%02u LOADED!", static_cast<unsigned>(std::clamp(finished_roll + 1, 1, 99)));
        c.text(tx, cy + 16u, hdr, palette::kLedGreen);
        c.text3(tx, cy + 32u, "36 EXPOSURES READY", palette::kPaper);
        c.text3(tx, cy + 44u, "PRESS ANY KEY TO SHOOT", palette::kLedAmber);
    }

    // Rewind progress bar along bottom of card
    const uint32_t bw = cw - 16u;
    c.rect(cx + 8u, cy + ch - 11u, bw, 4u, pack565(38, 40, 48));
    const uint32_t fill_w = static_cast<uint32_t>(std::lround(static_cast<float>(bw) * p));
    if (fill_w > 0u) {
        c.rect(cx + 8u, cy + ch - 11u, fill_w, 4u, (p < 0.78f) ? palette::kFujiRed : palette::kLedGreen);
    }
}

struct ShortcutEntry {
    const char *keys;
    const char *desc;
    uint16_t accent;
};

inline constexpr std::array<ShortcutEntry, 23> kShortcuts{{
    {"6 / ENTER",   "SHUTTER / START-STOP REC",   palette::kFujiRedHi},
    {"SPACE",       "SHUTTER / STOP RECORDING",   palette::kFujiRedHi},
    {"1 / 3 / 4",   "PHOTO / VIDEO / TIMELAPSE",  palette::kFujiRedHi},
    {"0",           "DRIVE MODE DIAL MENU",       palette::kFujiRedHi},
    {"7",           "PHOTO SIZE / VIDEO RES",     palette::kFujiRedHi},
    {"Z",           "DIGITAL ZOOM (1X TO 3X)",    palette::kFujiRedHi},
    {"A / D",       "PREV / NEXT FILM LUT",       palette::kLedAmber},
    {"5 / L",       "LIVE FILM SIM PICKER",       palette::kLedAmber},
    {"N",           "RESET FILTER TO NORMAL",     palette::kLedAmber},
    {"O / P",       "EV DIAL (-2.0 TO +2.0 EV)",  palette::kLedAmber},
    {"B",           "WHITE BALANCE PRESET",       palette::kLedAmber},
    {"U",           "ULTRA HDR (ISO 21496-1)",    palette::kLedGreen},
    {"I",           "QUARTZ DATE STAMP ON/OFF",   palette::kQuartzOrange},
    {"C",           "SKY COLOUR FIX (OFF-HIGH)",  palette::kLedAmber},
    {"S",           "CAMERA SETTINGS MENU",       palette::kPaper},
    {"T",           "VIEW: SUB-LCD / FULL OVF",   palette::kPaper},
    {"V",           "MULTI-AXIS LEVEL ON/OFF",    palette::kLedGreen},
    {"8",           "X100 SOUND / MIC ON-MUTE",   palette::kPaper},
    {"9 / G",       "PHOTO & VIDEO GALLERY",      palette::kLedGreen},
    {"W",           "WIFI SHARE / L:LIVE P:PAIR", palette::kLedGreen},
    {"E / R",       "CPU-GPU ENGINE / ROTATE",    palette::kPaper},
    {"FN+F/X/Z/C",  "ARROW KEYS (OR ;/. ,/)",     palette::kSilverBody},
    {"HOLD ESC 3S", "SAFE EXIT APP (OR Q)",       palette::kFujiRedHi},
}};

inline constexpr size_t kShortcutCount = kShortcuts.size();

// Scrollable full-screen Fujifilm X-Zero Shortcuts Guide (H key or Settings -> KEY SHORTCUTS).
// Uses crisp 5x7 pixel font throughout so every keycap and function is readable at a glance.
inline void draw_help_overlay(Canvas &c, size_t selected = 0) {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kFujiRed);
    c.text(14, 4, "KEY SHORTCUTS", palette::kDarkText);

    const size_t sel = std::min(selected, kShortcutCount - 1u);
    char pg[24];
    std::snprintf(pg, sizeof(pg), "%02u/%02u  ESC",
                  static_cast<unsigned>(sel + 1u),
                  static_cast<unsigned>(kShortcutCount));
    const uint32_t pgw = Canvas::text_width(pg);
    c.text(c.w - pgw - 6u, 4, pg, palette::kSilverEdge);

    constexpr size_t kVisible = 6;
    size_t start = 0;
    if (kShortcutCount > kVisible && sel >= kVisible / 2u) {
        start = std::min(sel - kVisible / 2u, kShortcutCount - kVisible);
    }

    for (size_t i = 0; i < kVisible && (start + i) < kShortcutCount; ++i) {
        const size_t idx = start + i;
        const uint32_t y = 19u + static_cast<uint32_t>(i) * 22u;
        const bool is_sel = (idx == sel);
        const auto &row = kShortcuts[idx];

        c.rect(4, y, c.w - 10u, 20, is_sel ? palette::kCharcoal : pack565(20, 22, 27));
        c.frame_rect(4, y, c.w - 10u, 20, is_sel ? palette::kSilverHi : pack565(36, 40, 48));
        c.rect(4, y, 3, 20, is_sel ? palette::kFujiRed : row.accent);

        // Recessed machined keycap badge on left (fits up to 11 crisp 5x7 chars)
        constexpr uint32_t kCapX = 10u;
        constexpr uint32_t kCapW = 76u;
        c.rect(kCapX, y + 3u, kCapW, 14u, pack565(13, 15, 19));
        c.frame_rect(kCapX, y + 3u, kCapW, 14u, is_sel ? palette::kSilverBody : palette::kGunmetal);
        const uint32_t kw = Canvas::text_width(row.keys);
        c.text(kCapX + ((kCapW > kw) ? (kCapW - kw) / 2u : 2u), y + 7u, row.keys, row.accent);

        // Bold 5x7 action description on right
        c.text(kCapX + kCapW + 7u, y + 7u, row.desc, is_sel ? palette::kPaper : palette::kMuted);
    }

    // Crisp right scrollbar
    const uint32_t sb_h = 130u;
    c.rect(c.w - 4u, 19u, 2u, sb_h, pack565(30, 34, 40));
    const uint32_t thumb_h = std::max<uint32_t>(14u, static_cast<uint32_t>(sb_h * kVisible / kShortcutCount));
    const uint32_t thumb_y = 19u + static_cast<uint32_t>(start * (sb_h - thumb_h) /
                                                         std::max<size_t>(1u, kShortcutCount - kVisible));
    c.rect(c.w - 4u, thumb_y, 2u, thumb_h, palette::kSilverHi);

    // Bottom 5x7 navigation strip
    c.rect(0, c.h - 17u, c.w, 17, pack565(14, 16, 20));
    c.rect(0, c.h - 17u, c.w, 1, palette::kSilverDark);
    c.text(8, c.h - 12u, "W/S ;/. SCROLL   A/D PG   H/ESC BACK", palette::kPaper);
}

inline void draw_look_picker(Canvas &c,
                             const std::vector<std::string> &filters,
                             size_t selected,
                             const std::string &active_filter,
                             const uint8_t *preview_rgb = nullptr,
                             uint32_t pw = 0,
                             uint32_t ph = 0,
                             bool preview_bgr = false) {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kFujiRed);
    std::string hdr = "FILM SIM " + std::to_string(filters.empty() ? 0 : (selected + 1)) + "/" +
                      std::to_string(filters.size());
    c.text(14, 4, hdr, palette::kDarkText);
    c.text3(c.w - 94u, 6, "ENTER OK  ESC BACK", palette::kSilverEdge);

    // Split-screen: left Fujifilm film-strip list with swatch codes; right LIVE LUT preview!
    const uint32_t list_w = (c.w >= 260u) ? 156u : (c.w / 2u);
    constexpr size_t kRows = 7;
    size_t start = 0;
    if (filters.size() > kRows && selected >= kRows / 2u) {
        start = std::min(selected - kRows / 2u, filters.size() - kRows);
    }
    for (size_t row = 0; row < kRows && (start + row) < filters.size(); ++row) {
        size_t idx = start + row;
        uint32_t y = 18u + static_cast<uint32_t>(row) * 19u;
        bool is_sel = (idx == selected);
        bool is_act = (filters[idx] == active_filter);
        FilmCardStyle card = film_card_style(filters[idx]);

        c.rect(3, y, list_w - 6u, 17, is_sel ? palette::kCharcoal : pack565(20, 22, 27));
        if (is_sel) {
            c.frame_rect(3, y, list_w - 6u, 17, palette::kSilverHi);
            c.rect(3, y, 2, 17, palette::kFujiRed);
        }
        // Mini film-carton color swatch + 2-char code
        c.rect(7, y + 3, 16, 11, card.top_col);
        c.rect(7, y + 3, 16, 2, card.stripe_col);
        c.text3(9, y + 6, card.code.substr(0, 3), palette::kPaper);

        std::string label = (is_act ? "*" : " ") + format_filter_label(filters[idx]);
        if (label.size() > 18) label.resize(18);
        c.text3(26, y + 6, label, is_sel ? palette::kPaper : palette::kMuted);
    }

    // Right live graded viewfinder preview window
    const uint32_t px = list_w + 2u;
    const uint32_t py = 18u;
    const uint32_t box_w = (c.w > px + 3u) ? (c.w - px - 3u) : 0u;
    const uint32_t box_h = (c.h > py + 18u) ? (c.h - py - 18u) : 0u;
    if (box_w > 8u && box_h > 8u) {
        c.rect(px, py, box_w, box_h, pack565(12, 14, 18));
        if (preview_rgb && pw > 0 && ph > 0) {
            c.blit_rgb_rect(px + 1, py + 1, box_w - 2u, box_h - 2u, preview_rgb, pw, ph, preview_bgr);
        } else {
            c.text3(px + 18, py + box_h / 2u - 3u, "NO PREVIEW", palette::kMuted);
        }
        c.frame_rect(px, py, box_w, box_h, palette::kSilverDark);
        if (selected < filters.size()) {
            FilmCardStyle cur_card = film_card_style(filters[selected]);
            c.blend_rect(px + 1, py + box_h - 15u, box_w - 2u, 14, palette::kPanelTint, 205);
            c.rect(px + 1, py + box_h - 15u, box_w - 2u, 1, cur_card.stripe_col);
            std::string cur_lbl = format_filter_label(filters[selected]);
            if (cur_lbl.size() > 24) cur_lbl.resize(24);
            c.text3(px + 5, py + box_h - 10u, cur_lbl, palette::kPaper);
        }
    }

    c.rect(0, c.h - 15u, c.w, 15, pack565(14, 16, 20));
    c.rect(0, c.h - 15u, c.w, 1, palette::kGunmetal);
    c.text3(5, c.h - 10u, "; / . OR W/S MOVE   ENTER APPLY   ESC BACK", palette::kMuted);
}

inline void draw_mode_menu(Canvas &c, Mode active_mode, size_t selected) {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kFujiRed);
    c.text(14, 4, "DRIVE MODE DIAL", palette::kDarkText);
    c.text3(c.w - 58u, 6, "ESC CLOSE", palette::kSilverEdge);

    static constexpr std::array<std::pair<Mode, const char *>, 3> rows{{
        {Mode::Photo,     "1  STILL PHOTO (8MP FULL-RES LUT)"},
        {Mode::Video,     "3  VIDEO RECORDING (H.264 + AAC)"},
        {Mode::Timelapse, "4  TIMELAPSE INTERVAL (MP4 EXPORT)"},
    }};
    for (size_t i = 0; i < rows.size(); ++i) {
        uint32_t y = 30u + static_cast<uint32_t>(i) * 34u;
        bool is_sel = (static_cast<size_t>(rows[i].first) == selected) ||
                      (selected == 1 && i == 0);
        bool is_act = (rows[i].first == active_mode);
        c.bevel_box(12, y, c.w - 24u, 24,
                    is_sel ? palette::kCharcoal : palette::kIdleFill,
                    is_sel ? palette::kSilverHi : palette::kSilverDark,
                    palette::kBodyBlack);
        if (is_act) c.rect(12, y, 3, 24, palette::kFujiRed);
        std::string line = (is_act ? "* " : "  ") + std::string(rows[i].second);
        c.text3(20, y + 9, line, is_sel ? palette::kPaper : palette::kMuted);
    }

    c.rect(0, c.h - 14u, c.w, 14, pack565(14, 16, 20));
    c.rect(0, c.h - 14u, c.w, 1, palette::kGunmetal);
    c.text3(8, c.h - 9u, "1 / 3 / 4 OR ;/. + ENTER TO SELECT   ESC CLOSE", palette::kMuted);
}

inline constexpr size_t kSetUltraHdr = 0;
inline constexpr size_t kSetEvComp = 1;
inline constexpr size_t kSetWhiteBal = 2;
inline constexpr size_t kSetWbShiftR = 3;
inline constexpr size_t kSetWbShiftB = 4;
inline constexpr size_t kSetQuickReview = 5;
inline constexpr size_t kSetReviewTime = 6;
inline constexpr size_t kSetQuartzDate = 7;
inline constexpr size_t kSetDateHdrGlow = 8;
inline constexpr size_t kSetViewFraming = 9;
inline constexpr size_t kSetSound = 10;
inline constexpr size_t kSetSkyFix = 11;
inline constexpr size_t kSetRender = 12;
inline constexpr size_t kSetUiLayout = 13;
inline constexpr size_t kSetLevelGuide = 14;
inline constexpr size_t kSetNewRoll = 15;
inline constexpr size_t kSetKeyShortcuts = 16;
inline constexpr size_t kSettingsItemCount = 17;

// Fujifilm X-Pro3 Camera Settings Menu (key S) using large crisp 5x7 pixel font throughout
// for effortless arm's-length legibility on the 320x170 LCD.
inline void draw_settings_menu(Canvas &c, const Settings &s, size_t selected, bool imu_available = true) {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kFujiRed);
    c.text(14, 4, "SETTINGS", palette::kDarkText);
    char pg[24];
    std::snprintf(pg, sizeof(pg), "%u/%u  ESC",
                  static_cast<unsigned>(std::min(selected + 1u, kSettingsItemCount)),
                  static_cast<unsigned>(kSettingsItemCount));
    const uint32_t pgw = Canvas::text_width(pg);
    c.text(c.w - pgw - 6u, 4, pg, palette::kSilverEdge);

    struct Row {
        const char *label;
        std::string val;
        uint16_t val_col;
    };

    const std::string ev_str = format_ev_value(s.ev) + " EV";
    const size_t wb_idx = static_cast<size_t>(std::clamp(s.wb_mode, 0, static_cast<int>(kWbModeNames.size()) - 1));
    const std::string wbr_str = format_wb_shift_axis(s.wb_shift_r, 'R');
    const std::string wbb_str = format_wb_shift_axis(s.wb_shift_b, 'B');
    char rev_s[16];
    std::snprintf(rev_s, sizeof(rev_s), "%.1fS", static_cast<double>(s.quick_review_ms) / 1000.0);
    static constexpr const char *kSkyNames[4] = {"OFF", "LOW", "MED", "HIGH"};
    std::string eng_up = s.render;
    for (char &ch : eng_up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    char roll_s[32];
    std::snprintf(roll_s, sizeof(roll_s), "R%02u %02u/36",
                  static_cast<unsigned>(std::clamp(s.roll_number, 1, 99)),
                  static_cast<unsigned>(std::clamp(s.roll_exp, 0, kRollCapacity)));

    const uint16_t wbr_col = (s.wb_shift_r > 0) ? palette::kFujiRedHi
                                                : ((s.wb_shift_r < 0) ? palette::kLedGreen : palette::kPaper);
    const uint16_t wbb_col = (s.wb_shift_b > 0) ? pack565(110, 195, 255)
                                                : ((s.wb_shift_b < 0) ? palette::kLedAmber : palette::kPaper);

    const std::array<Row, kSettingsItemCount> rows{{
        {"ULTRA HDR",     s.ultra_hdr ? "ON (ISO)" : "OFF",
         s.ultra_hdr ? palette::kLedGreen : palette::kMuted},
        {"EV COMP",       ev_str,
         (std::abs(s.ev) >= 0.05) ? palette::kLedAmber : palette::kPaper},
        {"WHITE BAL",     kWbModeNames[wb_idx],
         (s.wb_mode != 0) ? palette::kLedAmber : palette::kPaper},
        {"WB SHIFT R",    wbr_str,
         wbr_col},
        {"WB SHIFT B",    wbb_str,
         wbb_col},
        {"QUICK REVIEW",  s.quick_review ? "ON" : "OFF",
         s.quick_review ? palette::kLedGreen : palette::kMuted},
        {"REVIEW TIME",   rev_s,
         s.quick_review ? palette::kLedAmber : palette::kDimText},
        {"QUARTZ DATE",   s.date_stamp ? "ON" : "OFF",
         s.date_stamp ? palette::kQuartzOrange : palette::kMuted},
        {"DATE HDR GLOW", s.date_stamp_hdr_glow ? "ON (LED)" : "OFF",
         (s.date_stamp && s.ultra_hdr)
             ? (s.date_stamp_hdr_glow ? palette::kQuartzOrange : palette::kMuted)
             : palette::kDimText},
        {"VIEW FRAMING",  (s.view_framing == "wide") ? "WIDE FILL" : "4:3 FULL",
         (s.view_framing == "wide") ? palette::kLedAmber : palette::kLedGreen},
        {"X100 SOUND",    s.sound ? "ON" : "MUTE",
         s.sound ? palette::kLedGreen : palette::kMuted},
        {"SKY FIX",       kSkyNames[std::clamp(s.colour_fix, 0, 3)],
         (s.colour_fix > 0) ? palette::kLedAmber : palette::kMuted},
        {"RENDER",        eng_up,
         palette::kLedGreen},
        {"UI LAYOUT",     (s.ui_view == "ovf") ? "FULL OVF" : "SUB-LCD",
         palette::kPaper},
        {"LEVEL GUIDE",   !imu_available ? "NO IMU" : (s.level_guide ? "ON" : "OFF"),
         !imu_available ? palette::kDimText : (s.level_guide ? palette::kLedGreen : palette::kMuted)},
        {"NEW ROLL",      roll_s,
         palette::kLedAmber},
        {"KEY SHORTCUTS", "OPEN",
         palette::kLedGreen},
    }};

    constexpr size_t kVisible = 5;
    size_t start = 0;
    if (rows.size() > kVisible && selected >= kVisible / 2u) {
        start = std::min(selected - kVisible / 2u, rows.size() - kVisible);
    }

    for (size_t i = 0; i < kVisible && (start + i) < rows.size(); ++i) {
        const size_t idx = start + i;
        const uint32_t y = 19u + static_cast<uint32_t>(i) * 26u;
        const bool is_sel = (idx == selected);

        c.rect(5, y, c.w - 11u, 23, is_sel ? palette::kCharcoal : pack565(20, 22, 27));
        if (is_sel) {
            c.frame_rect(5, y, c.w - 11u, 23, palette::kSilverHi);
            c.rect(5, y, 4, 23, palette::kFujiRed);
        } else {
            c.frame_rect(5, y, c.w - 11u, 23, pack565(36, 40, 48));
        }

        // Bold 5x7 setting label on left
        c.text(14, y + 8, rows[idx].label, is_sel ? palette::kPaper : palette::kMuted);

        // Bold 5x7 right-aligned value pill with < > chevrons on active row
        std::string vtxt = is_sel ? ("< " + rows[idx].val + " >") : rows[idx].val;
        const uint32_t vw = Canvas::text_width(vtxt);
        const uint32_t pill_w = std::max<uint32_t>(vw + 12u, 78u);
        const uint32_t pill_x = (c.w > pill_w + 11u) ? (c.w - pill_w - 11u) : 140u;
        c.rect(pill_x, y + 3, pill_w, 17, pack565(13, 15, 19));
        c.frame_rect(pill_x, y + 3, pill_w, 17, is_sel ? palette::kSilverBody : palette::kGunmetal);
        c.text(pill_x + (pill_w - vw) / 2u, y + 8, vtxt, rows[idx].val_col);
    }

    // Crisp right scrollbar
    const uint32_t sb_h = 128u;
    c.rect(c.w - 4u, 19u, 2u, sb_h, pack565(30, 34, 40));
    const uint32_t thumb_h = static_cast<uint32_t>(sb_h * kVisible / rows.size());
    const uint32_t thumb_y = 19u + static_cast<uint32_t>(start * (sb_h - thumb_h) / std::max<size_t>(1u, rows.size() - kVisible));
    c.rect(c.w - 4u, thumb_y, 2u, thumb_h, palette::kSilverHi);

    // Crisp 5x7 bottom control strip
    c.rect(0, c.h - 17u, c.w, 17, pack565(14, 16, 20));
    c.rect(0, c.h - 17u, c.w, 1, palette::kSilverDark);
    c.text(8, c.h - 12u, ";/. MOVE   ,/ CHANGE   ESC/S BACK", palette::kPaper);
}

}  // namespace fb
