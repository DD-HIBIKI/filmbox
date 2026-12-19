// Portable C++20 unit tests for fb_canvas.hpp, fb_ui.hpp, fb_audio.hpp & fb_date_stamp.hpp.

#include "fb_audio.hpp"
#include "fb_canvas.hpp"
#include "fb_date_stamp.hpp"
#include "fb_ui.hpp"

#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

static void test_rgb565_and_blend() {
    uint16_t red = fb::pack565(255, 0, 0);
    assert(red == 0xF800);
    auto ur = fb::unpack565(red);
    assert(ur.r == 255 && ur.g == 0 && ur.b == 0);

    uint16_t green = fb::pack565(0, 255, 0);
    assert(green == 0x07E0);
    uint16_t blue = fb::pack565(0, 0, 255);
    assert(blue == 0x001F);

    fb::Canvas c(16, 16);
    c.clear(fb::pack565(200, 100, 50));
    uint16_t before = c.pixels[0];
    c.blend_rect(0, 0, 8, 8, {0, 0, 0}, 0);
    assert(c.pixels[0] == before);

    c.blend_rect(0, 0, 8, 8, {0, 255, 0}, 255);
    assert(c.pixels[0] == green);

    c.clear(fb::pack565(0, 0, 0));
    c.blend_rect(0, 0, 4, 4, {255, 255, 255}, 128);
    auto mid = fb::unpack565(c.pixels[0]);
    assert(mid.r >= 120 && mid.r <= 140);
    assert(mid.g >= 120 && mid.g <= 140);
    assert(mid.b >= 120 && mid.b <= 140);
}

static void test_fill_rgb_and_text() {
    // 1:1 RGB and BGR swap
    std::vector<uint8_t> frame(320 * 170 * 3, 0);
    for (size_t i = 0; i < 320 * 170; ++i) {
        frame[i * 3 + 0] = 255;  // R
        frame[i * 3 + 1] = 0;
        frame[i * 3 + 2] = 0;
    }
    fb::Canvas c(320, 170);
    c.fill_rgb(frame.data(), 320, 170, 320 * 3, false);
    assert(c.pixels[0] == fb::pack565(255, 0, 0));
    c.fill_rgb(frame.data(), 320, 170, 320 * 3, true);
    assert(c.pixels[0] == fb::pack565(0, 0, 255));

    // Aspect-fill scaling from 4:3
    std::vector<uint8_t> small(160 * 120 * 3, 255);
    c.clear(0);
    c.fill_rgb(small.data(), 160, 120, 160 * 3, false);
    assert(c.pixels[0] == fb::pack565(255, 255, 255));
    assert(c.pixels.back() == fb::pack565(255, 255, 255));

    // Text width consistency across case
    assert(fb::Canvas::text_width("FILMBOX") == fb::Canvas::text_width("filmbox"));
    assert(fb::Canvas::text_width("FILMBOX") > 20);
}

static void test_ui_screens_smoke() {
    fb::Canvas c(320, 170);
    fb::Settings s;
    fb::UiState ui;
    ui.fps = 25.0;
    ui.has_luts = true;
    ui.status = "SAVED 8MP 420MS";

    std::vector<uint8_t> frame(320 * 170 * 3, 96);

    fb::draw_boot_screen(c);
    s.ui_view = "sublcd";
    s.filter = "LUT:p_nn_abpy";
    s.ev = 0.5;
    s.wb_mode = 1;
    s.wb_shift_r = 2;
    s.wb_shift_b = -1;
    s.ultra_hdr = true;
    ui.filter_idx = 11;
    ui.filter_count = 12;
    fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
    s.ui_view = "ovf";
    s.clean_ui = true;
    s.zoom = 1.5;
    s.filter = "LUT:fuji_classic_chrome";
    ui.filter_idx = 3;
    fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
    fb::draw_help_overlay(c, 0);
    fb::draw_help_overlay(c, fb::kShortcutCount / 2u);
    fb::draw_help_overlay(c, fb::kShortcutCount - 1u);
    fb::draw_look_picker(c, {"NORMAL", "LUT:fuji_classic_chrome", "LUT:p_nn_abpy"}, 1, s.filter,
                         frame.data(), 320, 170, false);
    fb::draw_mode_menu(c, fb::Mode::Photo, 0);
    fb::draw_settings_menu(c, s, 0, true);
    s.date_stamp_hdr_glow = true;
    fb::draw_settings_menu(c, s, fb::kSetDateHdrGlow, true);
    fb::draw_settings_menu(c, s, fb::kSetLevelGuide, false);  // NO IMU state
    fb::draw_settings_menu(c, s, fb::kSettingsItemCount - 1, true);
    assert(fb::Canvas::text3_width("FILMBOX") > 20);
    assert(fb::kSettingsItemCount == 17);
    assert(fb::kShortcutCount == 23);

    // Line & circle clipping primitives must never write outside clip rect
    fb::Canvas lc(40, 40);
    const uint16_t kBg = fb::pack565(10, 10, 10);
    const uint16_t kFg = fb::pack565(0, 255, 0);
    lc.clear(kBg);
    lc.line_clipped(-10, -10, 50, 50, kFg, 10, 10, 30, 30);
    assert(lc.pixels[5 * 40 + 5] == kBg);
    assert(lc.pixels[15 * 40 + 15] == kFg);
    assert(lc.pixels[35 * 40 + 35] == kBg);
    lc.clear(kBg);
    lc.circle_clipped(20, 20, 10, kFg, 15, 15, 25, 25);
    assert(lc.pixels[10 * 40 + 20] == kBg);  // clipped outside [15,25)

    // Multi-axis level overlay: Scheme E (locked & tilted) + Scheme C (overhead) on both views
    auto count_color = [](const fb::Canvas &cv, uint16_t col,
                          uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) -> int {
        int n = 0;
        for (uint32_t y = y0; y < y1 && y < cv.h; ++y) {
            for (uint32_t x = x0; x < x1 && x < cv.w; ++x) {
                if (cv.pixels[static_cast<size_t>(y) * cv.w + x] == col) ++n;
            }
        }
        return n;
    };

    s.level_guide = true;
    ui.imu_available = true;
    ui.level_valid = true;
    ui.status = "READY";
    for (const char *view : {"sublcd", "ovf"}) {
        s.ui_view = view;
        // Scheme E locked green
        ui.level_overhead = false;
        ui.level_locked = true;
        ui.level_roll_deg = 0.0f;
        ui.level_pitch_deg = 0.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedGreen, 79, 21, 315, 151) > 40);

        // Scheme E tilted (white wings + amber pill)
        ui.level_locked = false;
        ui.level_portrait = 0;
        ui.level_roll_deg = 7.0f;
        ui.level_pitch_deg = 5.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedAmber, 160, 115, 315, 151) > 10);

        // Scheme E Portrait CW (+1) locked green & Portrait CCW (-1) tilted
        ui.level_portrait = 1;
        ui.level_locked = true;
        ui.level_roll_deg = 0.0f;
        ui.level_pitch_deg = 0.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedGreen, 79, 21, 315, 151) > 40);

        ui.level_portrait = -1;
        ui.level_locked = false;
        ui.level_roll_deg = 7.0f;
        ui.level_pitch_deg = 5.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedAmber, 160, 115, 315, 151) > 10);

        // Scheme C overhead bullseye (locked green & tilted amber)
        ui.level_portrait = 0;
        ui.level_overhead = true;
        ui.level_locked = true;
        ui.level_flat_x_deg = 0.0f;
        ui.level_flat_y_deg = 0.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedGreen, 79, 21, 315, 151) > 60);

        ui.level_locked = false;
        ui.level_flat_x_deg = 7.0f;
        ui.level_flat_y_deg = 5.0f;
        fb::draw_live_ui(c, s, ui, frame.data(), 320, 170, false);
        assert(count_color(c, fb::palette::kLedAmber, 79, 21, 315, 151) > 20);
    }

    // Direct geometry checks for Portrait CW (+1) vs Portrait CCW (-1) vertical wings, serifs & pitch shift
    {
        fb::Canvas pc(200, 140);
        const uint16_t kDark = fb::pack565(30, 34, 40);
        fb::UiState pst;
        pst.level_valid = true;
        pst.level_overhead = false;

        // Portrait CW (+1) locked: vertical green wings at x=100, open center at (100,70), left-pointing UP serif
        pc.clear(kDark);
        pst.level_portrait = 1;
        pst.level_locked = true;
        pst.level_roll_deg = 0.0f;
        pst.level_pitch_deg = 0.0f;
        fb::draw_level_overlay(pc, pst, 0, 0, 200, 140, 2, 138, 192, 132, 8, true);
        assert(pc.pixels[70 * 200 + 100] == kDark);                              // Open center clear
        assert(pc.pixels[(70 - 20) * 200 + 100] == fb::palette::kLedGreen);      // Top vertical wing
        assert(pc.pixels[(70 + 20) * 200 + 100] == fb::palette::kLedGreen);      // Bottom vertical wing
        assert(pc.pixels[(70 - 11) * 200 + (100 - 2)] == fb::palette::kLedGreen); // World-UP (-x) serif (r_in=11)
        assert(pc.pixels[(70 - 11) * 200 + (100 + 2)] != fb::palette::kLedGreen);

        // Portrait CCW (-1) locked: right-pointing world-UP (+x) serif
        pc.clear(kDark);
        pst.level_portrait = -1;
        fb::draw_level_overlay(pc, pst, 0, 0, 200, 140, 2, 138, 192, 132, 8, true);
        assert(pc.pixels[(70 - 20) * 200 + 100] == fb::palette::kLedGreen);
        assert(pc.pixels[(70 - 11) * 200 + (100 + 2)] == fb::palette::kLedGreen); // World-UP (+x) serif (r_in=11)
        assert(pc.pixels[(70 - 11) * 200 + (100 - 2)] != fb::palette::kLedGreen);

        // Pitch up (+10 deg) shifts horizon RIGHT (+x) in Portrait CW and LEFT (-x) in Portrait CCW
        pc.clear(kDark);
        pst.level_locked = false;
        pst.level_roll_deg = 0.0f;
        pst.level_pitch_deg = 10.0f;
        pst.level_portrait = 1;
        fb::draw_level_overlay(pc, pst, 0, 0, 200, 140, 2, 138, 192, 132, 8, true);
        assert(count_color(pc, fb::palette::kPaper, 105, 36, 114, 104) > 20);    // Shifted right (+x)
        assert(count_color(pc, fb::palette::kPaper, 86, 36, 95, 104) == 0);

        pc.clear(kDark);
        pst.level_portrait = -1;
        fb::draw_level_overlay(pc, pst, 0, 0, 200, 140, 2, 138, 192, 132, 8, true);
        assert(count_color(pc, fb::palette::kPaper, 86, 36, 95, 104) > 20);      // Shifted left (-x)
        assert(count_color(pc, fb::palette::kPaper, 105, 36, 114, 104) == 0);

        // CW roll (+15 deg) in both portrait orientations tilts top wing LEFT (-x) and bottom wing RIGHT (+x)
        for (int pdir : {1, -1}) {
            pc.clear(kDark);
            pst.level_locked = false;
            pst.level_portrait = pdir;
            pst.level_roll_deg = 15.0f;
            pst.level_pitch_deg = 0.0f;
            fb::draw_level_overlay(pc, pst, 0, 0, 200, 140, 2, 138, 192, 132, 8, true);
            assert(count_color(pc, fb::palette::kPaper, 85, 36, 99, 60) > 10);   // Top wing tilted left (-x)
            assert(count_color(pc, fb::palette::kPaper, 101, 80, 115, 104) > 10); // Bottom wing tilted right (+x)
            assert(count_color(pc, fb::palette::kPaper, 101, 36, 115, 60) == 0);
            assert(count_color(pc, fb::palette::kPaper, 85, 80, 99, 104) == 0);
        }
    }

    // Level overlay must stay hidden during shutter/ritual frames even when level_guide=true
    s.ui_view = "sublcd";
    ui.level_overhead = false;
    ui.level_portrait = 0;
    ui.level_locked = true;
    fb::Canvas c_off(320, 170), c_on(320, 170);
    s.level_guide = false;
    fb::draw_shutter_curtain(c_off, s, ui, frame.data(), 320, 170, false, 0.5f);
    s.level_guide = true;
    fb::draw_shutter_curtain(c_on, s, ui, frame.data(), 320, 170, false, 0.5f);
    assert(c_off.pixels == c_on.pixels);
    s.level_guide = false;

    // Smoke-test all 5 analog Film Ritual animations in both Option C (sublcd) & Option B (ovf)
    s.roll_number = 2;
    s.roll_exp = 14;
    s.date_stamp = true;
    for (const char *view : {"sublcd", "ovf"}) {
        s.ui_view = view;
        fb::draw_shutter_curtain(c, s, ui, frame.data(), 320, 170, false, 0.5f);
        fb::draw_shutter_curtain(c, s, ui, frame.data(), 320, 170, false, 1.0f);
        fb::draw_film_develop_frame(c, s, ui, frame.data(), 320, 170, false, 0.45f, "DEVELOPING NN...");
        fb::draw_film_advance_slide(c, s, ui, frame.data(), 320, 170, false, frame.data(), 320, 170, 0.5f);
        fb::draw_quick_review(c, s, ui, frame.data(), 320, 170, "SAVED 8MP  EXP 14/36  DATE");
        fb::draw_roll_rewind_ceremony(c, s, ui, 2, 18, 0.4f);
        fb::draw_roll_rewind_ceremony(c, s, ui, 2, 0, 0.9f);
    }
}

static void test_audio_and_quartz_date() {
    // 1. All 4 synthesized X100 Foley WAVs must produce valid RIFF/WAVE headers & non-silent PCM
    for (size_t i = 0; i < static_cast<size_t>(fb::SoundId::Count); ++i) {
        auto wav = fb::build_wav_bytes(static_cast<fb::SoundId>(i));
        assert(wav.size() > 1000u);
        assert(wav[0] == 'R' && wav[1] == 'I' && wav[2] == 'F' && wav[3] == 'F');
        assert(wav[8] == 'W' && wav[9] == 'A' && wav[10] == 'V' && wav[11] == 'E');
        int max_abs = 0;
        for (size_t off = 44; off + 1 < wav.size(); off += 2) {
            int16_t s = static_cast<int16_t>(static_cast<uint16_t>(wav[off]) |
                                             (static_cast<uint16_t>(wav[off + 1]) << 8));
            max_abs = std::max(max_abs, std::abs(static_cast<int>(s)));
        }
        assert(max_abs > 3000 && max_abs <= 32767);
    }

    // 2. Quartz Date Stamp burns luminous orange-red digits into bottom-right without touching top-left
    std::string today = fb::format_quartz_date_now();
    assert(today.size() == 9 && today[0] == '\'');

    fb::RgbImage dark;
    dark.w = 640;
    dark.h = 480;
    dark.pixels.assign(static_cast<size_t>(dark.w) * dark.h * 3u, 24);
    assert(fb::apply_quartz_date_stamp(dark, "'26 12 04"));
    // Top-left untouched
    assert(dark.pixels[0] == 24 && dark.pixels[1] == 24 && dark.pixels[2] == 24);
    // Bottom-right contains warm luminous orange-red core pixels (R > G > B, R >= 220)
    int hot_orange = 0;
    for (uint32_t y = 400; y < 475; ++y) {
        for (uint32_t x = 420; x < 630; ++x) {
            const uint8_t *p = dark.pixels.data() + (static_cast<size_t>(y) * dark.w + x) * 3u;
            if (p[0] >= 220 && p[0] > p[1] + 40 && p[1] > p[2] + 30) ++hot_orange;
        }
    }
    assert(hot_orange > 120);

    // Also legible on bright white background (ROI-adaptive deep crimson-vermilion for high contrast)
    fb::RgbImage bright;
    bright.w = 640;
    bright.h = 480;
    bright.pixels.assign(static_cast<size_t>(bright.w) * bright.h * 3u, 245);
    assert(fb::apply_quartz_date_stamp(bright, "'26 12 04"));
    int bright_crimson = 0;
    for (uint32_t y = 400; y < 475; ++y) {
        for (uint32_t x = 420; x < 630; ++x) {
            const uint8_t *p = bright.pixels.data() + (static_cast<size_t>(y) * bright.w + x) * 3u;
            if (p[0] >= 180 && p[0] > p[1] + 100 && p[2] < 80) ++bright_crimson;
        }
    }
    assert(bright_crimson > 120);
}

int main() {
    test_rgb565_and_blend();
    test_fill_rgb_and_text();
    test_ui_screens_smoke();
    test_audio_and_quartz_date();
    std::cout << "canvas_tests PASSED\n";
    return 0;
}
