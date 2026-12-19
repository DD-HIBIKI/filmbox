// Portable C++20 unit tests for fb_settings.hpp & fb_debounce.hpp.

#include "fb_debounce.hpp"
#include "fb_settings.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static void test_filmbox_091_compat() {
    // Exact payload from live HIBIKI ~/.config/filmbox/settings.json
    const std::string raw = R"({
  "sound": true,
  "filter": "LUT:p_nn_abpy",
  "resolution": 0,
  "video": 0,
  "rotation": 180,
  "preview_fps": 25,
  "timelapse_interval": 1,
  "lut_full_res": true,
  "clean_ui": true,
  "zoom": 1.0,
  "colour_fix": 2,
  "custom_future_key": {"nested": [1, 2, 3]},
  "custom_flag": false
})";
    std::vector<std::string> filters = {"NORMAL", "MONO", "LUT:p_nn_abpy", "LUT:fuji_acros"};
    auto s = fb::parse_settings_json(raw, filters);

    assert(s.sound == true);
    assert(s.filter == "LUT:p_nn_abpy");
    assert(s.resolution == 0);
    assert(s.video == 0);
    assert(s.rotation == 180);
    assert(s.preview_fps == 25);
    assert(s.timelapse_interval == 1);
    assert(s.lut_full_res == true);
    assert(s.clean_ui == true);
    assert(std::abs(s.zoom - 1.0) < 1e-6);
    assert(s.colour_fix == 2);
    assert(s.render == "auto");
    assert(s.date_stamp == true);
    assert(s.roll_number == 1);
    assert(s.roll_exp == 0);
    assert(s.quick_review == true);
    assert(s.quick_review_ms == 1000);
    assert(s.view_framing == "full43");
    assert(std::abs(s.ev - 0.0) < 1e-6);
    assert(s.wb_mode == 0);
    assert(s.wb_shift_r == 0);
    assert(s.wb_shift_b == 0);
    assert(s.ultra_hdr == true);
    assert(s.level_guide == false);
    assert(std::abs(s.level_roll_offset - 0.0) < 1e-6);
    assert(std::abs(s.level_pitch_offset - 0.0) < 1e-6);
    assert(s.extra_raw_json.count("custom_future_key") == 1);
    assert(s.extra_raw_json.at("custom_flag") == "false");

    // Round-trip serialization preserves all known + unknown keys
    s.render = "gpu";
    s.zoom = 1.5;
    s.date_stamp = false;
    s.roll_number = 3;
    s.roll_exp = 27;
    s.quick_review = false;
    s.quick_review_ms = 2000;
    s.view_framing = "wide";
    s.ev = -1.5;
    s.wb_mode = 3;
    s.wb_shift_r = 2;
    s.wb_shift_b = -3;
    s.ultra_hdr = false;
    s.level_guide = true;
    s.level_roll_offset = 1.5;
    s.level_pitch_offset = -2.25;
    std::string serialized = fb::serialize_settings_json(s);
    auto s2 = fb::parse_settings_json(serialized, filters);
    assert(s2.filter == "LUT:p_nn_abpy");
    assert(s2.render == "gpu");
    assert(std::abs(s2.zoom - 1.5) < 1e-6);
    assert(s2.clean_ui == true);
    assert(s2.lut_full_res == true);
    assert(s2.date_stamp == false);
    assert(s2.roll_number == 3);
    assert(s2.roll_exp == 27);
    assert(s2.quick_review == false);
    assert(s2.quick_review_ms == 2000);
    assert(s2.view_framing == "wide");
    assert(std::abs(s2.ev - (-1.5)) < 1e-6);
    assert(s2.wb_mode == 3);
    assert(s2.wb_shift_r == 2);
    assert(s2.wb_shift_b == -3);
    assert(s2.ultra_hdr == false);
    assert(s2.level_guide == true);
    assert(std::abs(s2.level_roll_offset - 1.5) < 1e-6);
    assert(std::abs(s2.level_pitch_offset - (-2.25)) < 1e-6);
    assert(s2.extra_raw_json.at("custom_future_key") == R"({"nested": [1, 2, 3]})");
    assert(s2.extra_raw_json.at("custom_flag") == "false");
}

static void test_validation_and_corrupt_json() {
    std::vector<std::string> filters = {"NORMAL", "MONO"};
    const std::string bad_vals = R"({
  "sound": 0,
  "filter": "LUT:does_not_exist",
  "resolution": 99,
  "rotation": 90,
  "preview_fps": 144,
  "zoom": 9.9,
  "colour_fix": -1,
  "render": "vulkan",
  "level_guide": 1,
  "level_roll_offset": 99.0,
  "level_pitch_offset": "nan"
})";
    auto s = fb::parse_settings_json(bad_vals, filters);
    assert(s.sound == false);  // numeric 0 bool fallback
    assert(s.filter == "NORMAL");
    assert(s.resolution == 0);
    assert(s.rotation == 180);
    assert(s.preview_fps == 25);
    assert(std::abs(s.zoom - 1.0) < 1e-6);
    assert(s.colour_fix == 2);
    assert(s.render == "auto");
    assert(s.level_guide == true);  // numeric 1 bool fallback
    assert(std::abs(s.level_roll_offset - 0.0) < 1e-6);
    assert(std::abs(s.level_pitch_offset - 0.0) < 1e-6);

    // Completely broken JSON falls back cleanly to defaults
    auto s_broken = fb::parse_settings_json("{not valid json", filters);
    assert(s_broken.filter == "NORMAL");
    assert(s_broken.preview_fps == 25);
    assert(s_broken.lut_full_res == true);
}

static void test_atomic_save_and_paths() {
    fs::path tmp_dir = fs::temp_directory_path() / "fb_native_settings_test";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir);

    fs::path cfg = tmp_dir / "settings.json";
    fb::Settings s;
    s.filter = "LUT:fuji_classic_chrome";
    s.zoom = 2.0;
    assert(fb::save_settings(cfg, s) == true);
    // Unchanged save is a no-op (protects SD card)
    assert(fb::save_settings(cfg, s) == false);

    auto loaded = fb::load_settings(cfg, {"NORMAL", "LUT:fuji_classic_chrome"});
    assert(loaded.filter == "LUT:fuji_classic_chrome");
    assert(std::abs(loaded.zoom - 2.0) < 1e-6);

    // Label formatting
    assert(fb::format_filter_label("LUT:fuji_classic_chrome") == "FUJI CLASSIC CHROME");
    assert(fb::format_filter_label("LUT:look_kodak_portra") == "KODAK PORTRA");
    assert(fb::format_filter_label("NORMAL") == "NORMAL");

    // Photo path reservation
    fs::path p1 = fb::reserve_photo_path(tmp_dir, true, "jpg");
    assert(p1.parent_path() == tmp_dir / "Photos");
    assert(p1.filename().string().starts_with("cyber_"));
    assert(p1.filename().string().ends_with("_8mp.jpg"));

    fs::remove_all(tmp_dir, ec);
}

static void test_debounce() {
    using namespace std::chrono;
    fb::SettingsDebounce d;
    auto t0 = steady_clock::now();
    assert(!d.pending());
    assert(!d.due(t0));

    d.mark(t0);
    assert(d.pending());
    assert(!d.due(t0 + milliseconds(500)));
    assert(d.due(t0 + milliseconds(1000)));

    // Repeated rapid marks still flush by 5s cap
    d.mark(t0 + milliseconds(4500));
    assert(d.due(t0 + milliseconds(5000)));

    // Failure retries after 2s
    d.failed(t0 + milliseconds(5000));
    assert(!d.due(t0 + milliseconds(6500)));
    assert(d.due(t0 + milliseconds(7000)));

    d.saved();
    assert(!d.pending());
}

int main() {
    test_filmbox_091_compat();
    test_validation_and_corrupt_json();
    test_atomic_save_and_paths();
    test_debounce();
    std::cout << "settings_tests PASSED\n";
    return 0;
}
