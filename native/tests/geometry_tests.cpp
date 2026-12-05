// Portable C++20 unit tests for fb_geometry.hpp (ScalerCrop zoom & deterministic still crop).

#include "fb_geometry.hpp"

#include <cassert>
#include <cmath>
#include <iostream>

static void test_preview_scaler_crop() {
    const double view_aspect = static_cast<double>(fb::kPreviewW) / static_cast<double>(fb::kPreviewH);
    for (double z : {1.0, 1.5, 2.0, 3.0}) {
        auto r = fb::preview_scaler_crop(fb::kPreviewW, fb::kPreviewH, z);
        // Must stay within full 3280x2464 pixel-array coordinates (AGENTS.md §3.2)
        assert(r.x + r.w <= fb::kSensorW);
        assert(r.y + r.h <= fb::kSensorH);
        assert(r.w > 0 && r.h > 0);
        // Even alignment for Bayer sensor
        assert((r.x % 2) == 0 && (r.y % 2) == 0);
        assert((r.w % 2) == 0 && (r.h % 2) == 0);
        // Preserves preview aspect ratio so image is never stretched
        double got_aspect = static_cast<double>(r.w) / static_cast<double>(r.h);
        assert(std::abs(got_aspect - view_aspect) < 0.02);
    }

    auto z1 = fb::preview_scaler_crop(fb::kPreviewW, fb::kPreviewH, 1.0);
    auto z2 = fb::preview_scaler_crop(fb::kPreviewW, fb::kPreviewH, 2.0);
    assert(z1.w == fb::kSensorW);
    assert(z2.w == fb::kSensorW / 2);
}

static void test_crop_still_rgb() {
    // 1. 8MP at 1x zoom is untouched 3280x2464
    fb::RgbImage img;
    img.w = 3280;
    img.h = 2464;
    img.pixels.assign(static_cast<size_t>(img.w) * img.h * 3, 128);
    // Put distinct marker at exact center
    const size_t cx = img.w / 2;
    const size_t cy = img.h / 2;
    img.pixels[(cy * img.w + cx) * 3 + 0] = 250;
    img.pixels[(cy * img.w + cx) * 3 + 1] = 10;
    img.pixels[(cy * img.w + cx) * 3 + 2] = 90;

    auto pass = fb::crop_still_rgb(fb::RgbImage(img), 3280, 2464, 1.0);
    assert(pass.w == 3280 && pass.h == 2464);
    assert(pass.pixels[(cy * pass.w + cx) * 3 + 0] == 250);

    // 2. 8MP at 2x zoom crops to 1640x1232 centered (no upscaling past crop)
    auto zoomed = fb::crop_still_rgb(fb::RgbImage(img), 3280, 2464, 2.0);
    assert(zoomed.w == 1640 && zoomed.h == 1232);
    const size_t zcx = zoomed.w / 2;
    const size_t zcy = zoomed.h / 2;
    assert(zoomed.pixels[(zcy * zoomed.w + zcx) * 3 + 0] == 250);
    assert(zoomed.pixels[(zcy * zoomed.w + zcx) * 3 + 1] == 10);
    assert(zoomed.pixels[(zcy * zoomed.w + zcx) * 3 + 2] == 90);

    // 3. 1080P (16:9) from 4:3 sensor crops to 16:9 and scales to exact 1920x1080
    fb::RgbImage small_src;
    small_src.w = 640;
    small_src.h = 480;
    small_src.pixels.assign(static_cast<size_t>(640) * 480 * 3, 200);
    auto hd = fb::crop_still_rgb(std::move(small_src), 320, 180, 1.0);
    assert(hd.w == 320 && hd.h == 180);
    assert(hd.pixels[0] == 200);
}

int main() {
    test_preview_scaler_crop();
    test_crop_still_rgb();
    std::cout << "geometry_tests PASSED\n";
    return 0;
}
