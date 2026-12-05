// Portable C++20 unit tests for fb_lut.hpp (3D .cube LUT, monochrome detection,
// sky-only colour fix, single-pass halation glow, and VC4-matching grain table).

#include "fb_film_cpu.hpp"
#include "fb_lut.hpp"

#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace fs = std::filesystem;

static fs::path write_test_cube(const fs::path &p, int n, bool monochrome) {
    std::ofstream out(p);
    out << "# synthetic test cube\n";
    out << "LUT_3D_SIZE " << n << "\n";
    for (int b = 0; b < n; ++b) {
        for (int g = 0; g < n; ++g) {
            for (int r = 0; r < n; ++r) {
                double rf = static_cast<double>(r) / (n - 1);
                double gf = static_cast<double>(g) / (n - 1);
                double bf = static_cast<double>(b) / (n - 1);
                if (monochrome) {
                    double l = 0.299 * rf + 0.587 * gf + 0.114 * bf;
                    out << l << " " << l << " " << l << "\n";
                } else {
                    // Slight warm shift: boost R, trim B
                    out << std::min(1.0, rf * 1.05) << " " << gf << " " << (bf * 0.9) << "\n";
                }
            }
        }
    }
    return p;
}

static void test_cube_parse_and_monochrome() {
    fs::path tmp = fs::temp_directory_path() / "fb_native_lut_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);

    auto color_lut = fb::load_cube_lut(write_test_cube(tmp / "warm.cube", 13, false));
    assert(color_lut.valid());
    assert(color_lut.size == 13);
    assert(color_lut.is_monochrome == false);
    assert(color_lut.atlas_rgb8.size() == 13u * 13u * 13u * 3u);

    uint8_t r, g, b;
    fb::eval_lut_trilinear(color_lut, 128, 128, 128, r, g, b);
    assert(r >= 132 && r <= 136);
    assert(g >= 127 && g <= 129);
    assert(b >= 113 && b <= 117);

    auto bw_lut = fb::load_cube_lut(write_test_cube(tmp / "acros.cube", 13, true));
    assert(bw_lut.valid());
    assert(bw_lut.is_monochrome == true);
    fb::eval_lut_trilinear(bw_lut, 200, 100, 50, r, g, b);
    assert(r == g && g == b);

    // Verify monochrome glow has ZERO orange tint (R == G == B) and color glow has warm tint (R > G > B)
    fb::RgbImage bright;
    bright.w = 64;
    bright.h = 64;
    bright.pixels.assign(64u * 64u * 3u, 250);

    auto bw_glow = fb::build_glow_single_pass(bright, bw_lut, 0, 210, 0.6f, 2);
    assert(bw_glow.w == 16 && bw_glow.h == 16);
    assert(bw_glow.pixels[0] > 100);
    assert(bw_glow.pixels[0] == bw_glow.pixels[1]);
    assert(bw_glow.pixels[1] == bw_glow.pixels[2]);

    auto col_glow = fb::build_glow_single_pass(bright, color_lut, 0, 210, 0.6f, 2);
    assert(col_glow.pixels[0] > col_glow.pixels[1]);
    assert(col_glow.pixels[1] > col_glow.pixels[2]);

    // Regression test: pure white highlights (255,255,255) through CPU halation screen blend
    // MUST stay white (R,G,B >= 245) and NEVER wrap 256 -> 0 into electric cyan (0,255,255)!
    {
        fs::path id_path = tmp / "identity_warm.cube";
        std::ofstream out(id_path);
        out << "LUT_3D_SIZE 5\n";
        for (int bi = 0; bi < 5; ++bi) {
            for (int gi = 0; gi < 5; ++gi) {
                for (int ri = 0; ri < 5; ++ri) {
                    double rf = static_cast<double>(ri) / 4.0;
                    double gf = static_cast<double>(gi) / 4.0;
                    double bf = static_cast<double>(bi) / 4.0;
                    // Slightly warm midtones so is_monochrome=false, pure white (1,1,1) at corner!
                    if (ri == 2 && gi == 2 && bi == 2) gf = 0.48;
                    out << rf << " " << gf << " " << bf << "\n";
                }
            }
        }
        out.close();
        auto id_lut = fb::load_cube_lut(id_path);
        assert(!id_lut.is_monochrome);

        fb::RgbImage white_img;
        white_img.w = 64;
        white_img.h = 64;
        white_img.pixels.assign(64u * 64u * 3u, 255);
        fb::render_film_cpu(white_img, id_lut, 0, /*halation=*/true, /*grain=*/0.0f, 2);
        for (size_t i = 0; i < 64u * 64u; ++i) {
            assert(white_img.pixels[i * 3 + 0] == 255);
            assert(white_img.pixels[i * 3 + 1] == 255);
            assert(white_img.pixels[i * 3 + 2] == 255);
        }
    }

    fs::remove_all(tmp, ec);
}

static void test_sky_only_colour_fix() {
    // Neutral / skin / foliage (B <= G) must be 0/255 untouched!
    assert(fb::sky_fix_green(200, 200, fb::colour_fix_sky_q8(2)) == 200);
    assert(fb::sky_fix_green(180, 120, fb::colour_fix_sky_q8(3)) == 180);

    // Blue-magenta sky (B > G) lifts G toward B by k=0.20 (MED)
    uint8_t lifted = fb::sky_fix_green(100, 200, fb::colour_fix_sky_q8(2));
    assert(lifted == 120);

    // OFF preset (0) leaves even blue pixels untouched
    assert(fb::sky_fix_green(100, 200, fb::colour_fix_sky_q8(0)) == 100);

    // Multi-threaded image pass
    fb::RgbImage img;
    img.w = 128;
    img.h = 128;
    img.pixels.resize(128u * 128u * 3u);
    for (size_t i = 0; i < 128u * 128u; ++i) {
        img.pixels[i * 3 + 0] = 150;
        img.pixels[i * 3 + 1] = 100;
        img.pixels[i * 3 + 2] = (i % 2 == 0) ? 200 : 80;
    }
    fb::apply_colour_fix_rgb(img, 2, 4);
    assert(img.pixels[0 * 3 + 1] == 120);  // sky pixel lifted
    assert(img.pixels[1 * 3 + 1] == 100);  // warm pixel untouched

    // Fujifilm WB Shift (R+2, B-2) boosts R and warms B without altering G when B <= G
    fb::RgbImage wb_img;
    wb_img.w = 16;
    wb_img.h = 16;
    wb_img.pixels.assign(16u * 16u * 3u, 128);
    fb::apply_colour_fix_rgb(wb_img, 0, 2, +2, -2);
    assert(wb_img.pixels[0] > 135 && wb_img.pixels[0] <= 145);  // +9% red
    assert(wb_img.pixels[1] == 128);                           // G untouched
    assert(wb_img.pixels[2] >= 112 && wb_img.pixels[2] < 121); // -9% blue
}

static void test_grain_table() {
    const auto &t = fb::grain_noise_table();
    int mn = 127, mx = -127;
    long sum = 0;
    for (int8_t v : t) {
        mn = std::min(mn, static_cast<int>(v));
        mx = std::max(mx, static_cast<int>(v));
        sum += v;
    }
    assert(mn < -80 && mx > 80);
    double mean = static_cast<double>(sum) / static_cast<double>(t.size());
    assert(std::abs(mean) < 5.0);
}

int main() {
    test_cube_parse_and_monochrome();
    test_sky_only_colour_fix();
    test_grain_table();
    std::cout << "lut_tests PASSED\n";
    return 0;
}
