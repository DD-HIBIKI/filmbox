// Portable C++20 unit tests for fb_hdr.hpp (ISO 21496-1 + CIPA MPF + Ultra HDR Gain Map).
// Strictly parses back every binary JPEG marker, MPF TIFF-relative offset, ISO 21496-1
// rational header, and XMP Container:Directory Item:Length byte-for-byte.

#include "fb_date_stamp.hpp"
#include "fb_hdr.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static uint16_t rd_u16_be(const std::vector<uint8_t> &b, size_t off) {
    return static_cast<uint16_t>((static_cast<uint16_t>(b[off]) << 8) | b[off + 1]);
}

static uint32_t rd_u32_be(const std::vector<uint8_t> &b, size_t off) {
    return (static_cast<uint32_t>(b[off]) << 24) | (static_cast<uint32_t>(b[off + 1]) << 16) |
           (static_cast<uint32_t>(b[off + 2]) << 8) | static_cast<uint32_t>(b[off + 3]);
}

// Build a minimal structurally valid JPEG stub: SOI + APP0 JFIF + dummy payload + EOI
static std::vector<uint8_t> make_stub_jpeg(size_t body_bytes, uint8_t fill) {
    std::vector<uint8_t> j;
    j.push_back(0xFFu); j.push_back(0xD8u);  // SOI
    // APP0 JFIF (18 bytes total including marker & len)
    j.push_back(0xFFu); j.push_back(0xE0u);
    j.push_back(0x00u); j.push_back(0x10u);
    const uint8_t jfif[14] = {'J','F','I','F',0, 1,1, 0, 0,1, 0,1, 0,0};
    j.insert(j.end(), jfif, jfif + 14);
    // DQT dummy marker
    j.push_back(0xFFu); j.push_back(0xDBu);
    uint16_t seg_len = static_cast<uint16_t>(body_bytes + 2u);
    j.push_back(static_cast<uint8_t>((seg_len >> 8) & 0xFFu));
    j.push_back(static_cast<uint8_t>(seg_len & 0xFFu));
    j.insert(j.end(), body_bytes, fill);
    j.push_back(0xFFu); j.push_back(0xD9u);  // EOI
    return j;
}

static void test_gain_map_bracket_and_fallback() {
    // 1. Real 2-frame -2 EV bracket: left half dark shadows (40), right half clipped sky/lamp (255 in SDR, 210 in -2EV dark!)
    fb::RgbImage sdr;
    sdr.w = 128;
    sdr.h = 96;
    sdr.pixels.resize(static_cast<size_t>(sdr.w) * sdr.h * 3u);
    for (uint32_t y = 0; y < sdr.h; ++y) {
        for (uint32_t x = 0; x < sdr.w; ++x) {
            uint8_t v = (x < sdr.w / 2u) ? 40u : 255u;
            size_t o = (static_cast<size_t>(y) * sdr.w + x) * 3u;
            sdr.pixels[o + 0] = v;
            sdr.pixels[o + 1] = v;
            sdr.pixels[o + 2] = v;
        }
    }

    fb::RgbImage dark;
    dark.w = 32;
    dark.h = 24;
    dark.pixels.resize(static_cast<size_t>(dark.w) * dark.h * 3u);
    for (uint32_t y = 0; y < dark.h; ++y) {
        for (uint32_t x = 0; x < dark.w; ++x) {
            uint8_t v = (x < dark.w / 2u) ? 16u : 210u;
            size_t o = (static_cast<size_t>(y) * dark.w + x) * 3u;
            dark.pixels[o + 0] = v;
            dark.pixels[o + 1] = v;
            dark.pixels[o + 2] = v;
        }
    }

    auto gm = fb::compute_hdr_gain_map(sdr, dark, 2.0);
    assert(gm.used_bracket == true);
    assert(gm.w == 32u && gm.h == 24u);
    assert(gm.gray.size() == 32u * 24u);
    assert(gm.max_stops >= 1.35f && gm.max_stops <= 2.6f);
    // Deep shadow region must stay 0 (zero ghosting / preserves Fujifilm shadows!)
    assert(gm.gray[static_cast<size_t>(12) * 32u + 4u] == 0u);
    // Bright clipped highlight region must have strong positive HDR gain (>200/255)!
    assert(gm.gray[static_cast<size_t>(12) * 32u + 26u] > 200u);

    // 2. Single-shot fallback when dark bracket is empty
    fb::RgbImage empty_dark;
    auto gm_fb = fb::compute_hdr_gain_map(sdr, empty_dark, 0.0);
    assert(gm_fb.used_bracket == false);
    assert(gm_fb.w == 32u && gm_fb.h == 24u);
    assert(gm_fb.gray[static_cast<size_t>(12) * 32u + 4u] == 0u);
    assert(gm_fb.gray[static_cast<size_t>(12) * 32u + 26u] > 200u);

    // A dark frame with insufficient exposure separation must not dictate
    // guide dimensions, including when the input sizes differ after zoom.
    fb::RgbImage mismatched{40u, 30u, std::vector<uint8_t>(40u * 30u * 3u, 220u)};
    const auto guide = fb::make_hdr_guide(sdr, mismatched, 0.5);
    assert(guide.w == 32u && guide.h == 24u);
    auto fallback = fb::compute_hdr_gain_map_from_guide(guide, mismatched, 0.5, {}, false);
    assert(!fallback.used_bracket && fallback.gray == gm_fb.gray);
    auto invalid = fb::compute_hdr_gain_map_from_guide(guide, mismatched, 2.0, {}, false);
    assert(!invalid.used_bracket && invalid.gray == gm_fb.gray);
}

static void test_iso21496_mpf_xmp_binary_container() {
    auto pri_stub = make_stub_jpeg(120, 0x11u);
    auto gm_stub = make_stub_jpeg(48, 0x22u);
    const float kStops = 2.15f;

    auto out = fb::assemble_ultrahdr_jpeg(pri_stub, gm_stub, kStops);
    assert(out.size() > pri_stub.size() + gm_stub.size());
    assert(out[0] == 0xFFu && out[1] == 0xD8u);
    assert(out[out.size() - 2] == 0xFFu && out[out.size() - 1] == 0xD9u);

    // Walk primary JPEG markers until its EOI (FF D9)
    bool found_pri_xmp = false;
    bool found_pri_iso = false;
    bool found_mpf = false;
    size_t pri_xmp_gainmap_len = 0;
    size_t mpf_tiff_pos = 0;
    uint32_t mpf_pri_size = 0;
    uint32_t mpf_gm_size = 0;
    uint32_t mpf_gm_rel_off = 0;

    size_t pos = 2u;
    size_t pri_end = 0;
    while (pos + 2u <= out.size()) {
        assert(out[pos] == 0xFFu);
        uint8_t marker = out[pos + 1];
        if (marker == 0xD9u) {
            pri_end = pos + 2u;
            break;
        }
        uint16_t len = rd_u16_be(out, pos + 2u);
        assert(len >= 2u);
        size_t pay_off = pos + 4u;
        size_t pay_len = len - 2u;
        assert(pay_off + pay_len <= out.size());

        if (marker == 0xE1u && pay_len > 29u &&
            std::memcmp(out.data() + pay_off, "http://ns.adobe.com/xap/1.0/\0", 29) == 0) {
            std::string xml(reinterpret_cast<const char *>(out.data() + pay_off + 29u), pay_len - 29u);
            assert(xml.find("Container:Directory") != std::string::npos);
            assert(xml.find("Item:Semantic=\"GainMap\"") != std::string::npos);
            size_t lp = xml.find("Item:Length=\"");
            assert(lp != std::string::npos);
            pri_xmp_gainmap_len = std::stoull(xml.substr(lp + 13u));
            found_pri_xmp = true;
        } else if (marker == 0xE2u && pay_len == 32u &&
                   std::memcmp(out.data() + pay_off, "urn:iso:std:iso:ts:21496:-1\0", 28) == 0) {
            assert(rd_u16_be(out, pay_off + 28u) == 0u);  // min_version
            assert(rd_u16_be(out, pay_off + 30u) == 0u);  // writer_version
            found_pri_iso = true;
        } else if (marker == 0xE2u && pay_len == 86u &&
                   std::memcmp(out.data() + pay_off, "MPF\0", 4) == 0) {
            mpf_tiff_pos = pay_off + 4u;
            assert(out[mpf_tiff_pos] == 'M' && out[mpf_tiff_pos + 1] == 'M');
            assert(rd_u16_be(out, mpf_tiff_pos + 2u) == 0x002Au);
            assert(rd_u32_be(out, mpf_tiff_pos + 4u) == 8u);
            size_t ifd = mpf_tiff_pos + 8u;
            assert(rd_u16_be(out, ifd) == 3u);
            size_t mp_entries = mpf_tiff_pos + 50u;
            // Entry 0: Primary
            assert(rd_u32_be(out, mp_entries + 0u) == 0x00030000u);
            mpf_pri_size = rd_u32_be(out, mp_entries + 4u);
            assert(rd_u32_be(out, mp_entries + 8u) == 0u);
            // Entry 1: Gain Map
            assert(rd_u32_be(out, mp_entries + 16u) == 0x00000000u);
            mpf_gm_size = rd_u32_be(out, mp_entries + 20u);
            mpf_gm_rel_off = rd_u32_be(out, mp_entries + 24u);
            found_mpf = true;
        }
        pos = pay_off + pay_len;
    }

    assert(found_pri_xmp && found_pri_iso && found_mpf);
    assert(pri_end > 0u);
    assert(mpf_pri_size == pri_end);

    // CRITICAL: MPF TIFF-header-relative offset MUST land byte-for-byte on secondary Gain Map SOI (FF D8)!
    const size_t sec_start = mpf_tiff_pos + mpf_gm_rel_off;
    assert(sec_start == pri_end);
    assert(sec_start + mpf_gm_size == out.size());
    assert(pri_xmp_gainmap_len == mpf_gm_size);
    assert(out[sec_start] == 0xFFu && out[sec_start + 1u] == 0xD8u);

    // Walk secondary Gain Map JPEG markers and verify APP1 hdrgm XMP + APP2 ISO 21496-1 full metadata!
    bool found_gm_xmp = false;
    bool found_gm_iso = false;
    pos = sec_start + 2u;
    while (pos + 2u <= out.size()) {
        assert(out[pos] == 0xFFu);
        uint8_t marker = out[pos + 1];
        if (marker == 0xD9u) {
            assert(pos + 2u == out.size());
            break;
        }
        uint16_t len = rd_u16_be(out, pos + 2u);
        size_t pay_off = pos + 4u;
        size_t pay_len = len - 2u;
        if (marker == 0xE1u && pay_len > 29u &&
            std::memcmp(out.data() + pay_off, "http://ns.adobe.com/xap/1.0/\0", 29) == 0) {
            std::string xml(reinterpret_cast<const char *>(out.data() + pay_off + 29u), pay_len - 29u);
            assert(xml.find("hdrgm:GainMapMax=\"2.150000\"") != std::string::npos);
            assert(xml.find("hdrgm:BaseRenditionIsHDR=\"False\"") != std::string::npos);
            found_gm_xmp = true;
        } else if (marker == 0xE2u && pay_len == 89u &&
                   std::memcmp(out.data() + pay_off, "urn:iso:std:iso:ts:21496:-1\0", 28) == 0) {
            assert(rd_u16_be(out, pay_off + 28u) == 0u);  // min_version
            assert(rd_u16_be(out, pay_off + 30u) == 0u);  // writer_version
            assert(out[pay_off + 32u] == 0x40u);          // single-ch + use_base_colour_space=1
            assert(rd_u32_be(out, pay_off + 33u) == 0u);  // base_hdr_headroom_n
            assert(rd_u32_be(out, pay_off + 37u) == 1u);  // base_hdr_headroom_d
            uint32_t alt_n = rd_u32_be(out, pay_off + 41u);
            uint32_t alt_d = rd_u32_be(out, pay_off + 45u);
            assert(alt_d == 1000000u && std::abs(static_cast<double>(alt_n) / alt_d - kStops) < 1e-4);
            // Channel 0: gain_map_min=0/1, gain_map_max=2.15, gamma=1/1, base_off=1/64, alt_off=1/64
            assert(rd_u32_be(out, pay_off + 49u) == 0u && rd_u32_be(out, pay_off + 53u) == 1u);
            assert(rd_u32_be(out, pay_off + 57u) == alt_n && rd_u32_be(out, pay_off + 61u) == 1000000u);
            assert(rd_u32_be(out, pay_off + 65u) == 1u && rd_u32_be(out, pay_off + 69u) == 1u);
            assert(rd_u32_be(out, pay_off + 73u) == 1u && rd_u32_be(out, pay_off + 77u) == 64u);
            assert(rd_u32_be(out, pay_off + 81u) == 1u && rd_u32_be(out, pay_off + 85u) == 64u);
            found_gm_iso = true;
        }
        pos = pay_off + pay_len;
    }
    assert(found_gm_xmp && found_gm_iso);
}

static void test_ppm_and_hdr_raw_diag() {
    // 1. Build a 64x48 raw0 image (left half midtone 180 -> lin ~0.456, right half clipped 255)
    //    and a 16x12 dark_small image (left half 98 -> lin ~0.122 => ratio ~3.73, right half 200)
    fb::RgbImage raw0;
    raw0.w = 64;
    raw0.h = 48;
    raw0.pixels.resize(static_cast<size_t>(raw0.w) * raw0.h * 3u);
    for (uint32_t y = 0; y < raw0.h; ++y) {
        for (uint32_t x = 0; x < raw0.w; ++x) {
            uint8_t v = (x < raw0.w / 2u) ? 180u : 255u;
            size_t o = (static_cast<size_t>(y) * raw0.w + x) * 3u;
            raw0.pixels[o + 0] = v;
            raw0.pixels[o + 1] = v;
            raw0.pixels[o + 2] = v;
        }
    }

    fb::RgbImage dark;
    dark.w = 16;
    dark.h = 12;
    dark.pixels.resize(static_cast<size_t>(dark.w) * dark.h * 3u);
    for (uint32_t y = 0; y < dark.h; ++y) {
        for (uint32_t x = 0; x < dark.w; ++x) {
            uint8_t v = (x < dark.w / 2u) ? 98u : 200u;
            size_t o = (static_cast<size_t>(y) * dark.w + x) * 3u;
            dark.pixels[o + 0] = v;
            dark.pixels[o + 1] = v;
            dark.pixels[o + 2] = v;
        }
    }

    const auto diag = fb::compute_hdr_raw_diag_stats(raw0, dark);
    assert(diag.total_px == 64u * 48u);
    assert(std::abs(diag.clipped_any250_pct - 50.0) < 0.01);
    assert(std::abs(diag.clipped_all250_pct - 50.0) < 0.01);
    assert(std::abs(diag.clipped_any254_pct - 50.0) < 0.01);
    assert(diag.mid_samples == 8u * 12u);
    assert(diag.eff_ratio_mid_p50 > 3.5 && diag.eff_ratio_mid_p50 < 4.0);
    assert(diag.hi_samples == 0u);

    // 2. Verify lossless binary PPM (P6) header & exact pixel payload round-trip
    namespace fs = std::filesystem;
    const fs::path tmp_ppm = fs::temp_directory_path() / "fb_hdr_test_dark.ppm";
    fb::write_ppm_p6(dark, tmp_ppm);
    std::ifstream in(tmp_ppm, std::ios::binary);
    assert(in.good());
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::error_code ec;
    fs::remove(tmp_ppm, ec);

    const std::string expected_hdr = "P6\n16 12\n255\n";
    assert(bytes.size() == expected_hdr.size() + dark.pixels.size());
    assert(std::memcmp(bytes.data(), expected_hdr.data(), expected_hdr.size()) == 0);
    assert(std::memcmp(bytes.data() + expected_hdr.size(), dark.pixels.data(), dark.pixels.size()) == 0);
}

static void test_hdr_isp_calibration_and_auto_skip() {
    // Synthesize an unclipped diffuse scene under exact IMX219 ISP gamma curve:
    // raw0 has midtone (120) and bright unclipped paper (220), dark is exact -2 EV (lin / 4).
    const auto &isp_lin = fb::hdr_detail::isp_to_linear_lut();
    auto lin_to_isp_u8 = [&](float target_lin) -> uint8_t {
        uint8_t best = 0;
        float best_err = 1e9f;
        for (int v = 0; v < 256; ++v) {
            float err = std::abs(isp_lin[static_cast<size_t>(v)] - target_lin);
            if (err < best_err) {
                best_err = err;
                best = static_cast<uint8_t>(v);
            }
        }
        return best;
    };

    const uint8_t d120 = lin_to_isp_u8(isp_lin[120] * 0.25f);
    const uint8_t d220 = lin_to_isp_u8(isp_lin[220] * 0.25f);

    fb::RgbImage sdr;
    sdr.w = 128;
    sdr.h = 96;
    sdr.pixels.resize(static_cast<size_t>(sdr.w) * sdr.h * 3u);
    fb::RgbImage raw0_small;
    raw0_small.w = 32;
    raw0_small.h = 24;
    raw0_small.pixels.resize(static_cast<size_t>(raw0_small.w) * raw0_small.h * 3u);
    fb::RgbImage dark_small;
    dark_small.w = 32;
    dark_small.h = 24;
    dark_small.pixels.resize(static_cast<size_t>(dark_small.w) * dark_small.h * 3u);

    for (uint32_t y = 0; y < sdr.h; ++y) {
        for (uint32_t x = 0; x < sdr.w; ++x) {
            // Even if LUT/halation lifted SDR paper to 238, raw0_small knows it wasn't clipped!
            uint8_t sv = (x < sdr.w / 2u) ? 125u : 238u;
            size_t o = (static_cast<size_t>(y) * sdr.w + x) * 3u;
            sdr.pixels[o + 0] = sv;
            sdr.pixels[o + 1] = sv;
            sdr.pixels[o + 2] = sv;
        }
    }
    for (uint32_t y = 0; y < 24u; ++y) {
        for (uint32_t x = 0; x < 32u; ++x) {
            uint8_t rv = (x < 16u) ? 120u : 220u;
            uint8_t dv = (x < 16u) ? d120 : d220;
            size_t o = (static_cast<size_t>(y) * 32u + x) * 3u;
            raw0_small.pixels[o + 0] = rv;
            raw0_small.pixels[o + 1] = rv;
            raw0_small.pixels[o + 2] = rv;
            dark_small.pixels[o + 0] = dv;
            dark_small.pixels[o + 1] = dv;
            dark_small.pixels[o + 2] = dv;
        }
    }

    auto gm = fb::compute_hdr_gain_map(sdr, dark_small, 2.0, raw0_small, /*is_film_lut=*/true);
    assert(gm.used_bracket == true);
    assert(gm.gray.empty());
    assert(gm.max_stops == 0.0f);
}

static void test_hdr_handheld_shift_guided_edge_and_stamp_suppress() {
    // 256x192 scene (1/4 = 64x48) with rich texture for alignment, a genuinely clipped bright lamp
    // right next to a black frame, and dark_small shifted by handheld motion (+3, -2) @ 1/4 scale.
    const uint32_t W = 256, H = 192;
    const uint32_t GW = 64, GH = 48;
    const auto &isp_lin = fb::hdr_detail::isp_to_linear_lut();
    auto lin_to_isp_u8 = [&](float target_lin) -> uint8_t {
        uint8_t best = 0;
        float best_err = 1e9f;
        for (int v = 0; v < 256; ++v) {
            float err = std::abs(isp_lin[static_cast<size_t>(v)] - target_lin);
            if (err < best_err) {
                best_err = err;
                best = static_cast<uint8_t>(v);
            }
        }
        return best;
    };

    auto scene_raw0_at = [](int gx, int gy) -> uint8_t {
        // Clipped lamp on right half (x in [36..58], y in [8..40])
        if (gx >= 36 && gx <= 58 && gy >= 8 && gy <= 40) return 255u;
        // Crisp black doorframe immediately left of the lamp (x in [24..35], y in [8..40])
        if (gx >= 24 && gx <= 35 && gy >= 8 && gy <= 40) return 20u;
        // High-contrast 8x8 tile pattern elsewhere for unambiguous 2D NCC lock
        const bool chk = (((gx / 6) + (gy / 6)) & 1) != 0;
        return chk ? 185u : 75u;
    };
    const uint8_t d_lamp = 225u;  // genuinely bright in -2 EV (~0.75 * 4 = 3.0x => ~1.56 stops)
    const uint8_t d_blk = lin_to_isp_u8(isp_lin[20] * 0.25f);
    const uint8_t d_hi = lin_to_isp_u8(isp_lin[185] * 0.25f);
    const uint8_t d_lo = lin_to_isp_u8(isp_lin[75] * 0.25f);
    auto scene_dark_at = [&](int gx, int gy) -> uint8_t {
        // A thin grille is visible only in the aligned -2 EV frame. The lamp
        // is uniformly clipped in both the SDR and the 0 EV reference.
        if (gx == 45 && gy >= 15 && gy <= 33) return 158u;
        if (gx >= 36 && gx <= 58 && gy >= 8 && gy <= 40) return d_lamp;
        if (gx >= 24 && gx <= 35 && gy >= 8 && gy <= 40) return d_blk;
        const bool chk = (((gx / 6) + (gy / 6)) & 1) != 0;
        return chk ? d_hi : d_lo;
    };

    fb::RgbImage sdr;
    sdr.w = W;
    sdr.h = H;
    sdr.pixels.resize(static_cast<size_t>(W) * H * 3u);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            uint8_t v = scene_raw0_at(static_cast<int>(x / 4u), static_cast<int>(y / 4u));
            size_t o = (static_cast<size_t>(y) * W + x) * 3u;
            sdr.pixels[o + 0] = v;
            sdr.pixels[o + 1] = v;
            sdr.pixels[o + 2] = v;
        }
    }

    fb::RgbImage raw0_small = fb::downsample_rgb_box(sdr, GW, GH, 1);

    // Simulate grading a bright patch below the SDR dark guard. The aligned
    // dark frame still has detail here and must not override the final grade.
    for (uint32_t y = 20u * 4; y < 28u * 4; ++y) {
        for (uint32_t x = 50u * 4; x < 55u * 4; ++x) {
            std::fill_n(sdr.pixels.data() + (y * W + x) * 3u, 3, 78u);
        }
    }

    // Shift dark_small by (dx=+3, dy=-2): feature at raw0(gx, gy) appears at dark(gx+3, gy-2)
    constexpr int kDx = 3;
    constexpr int kDy = -2;
    fb::RgbImage dark_small;
    dark_small.w = GW;
    dark_small.h = GH;
    dark_small.pixels.resize(static_cast<size_t>(GW) * GH * 3u);
    for (uint32_t y = 0; y < GH; ++y) {
        for (uint32_t x = 0; x < GW; ++x) {
            int sx = std::clamp(static_cast<int>(x) - kDx, 0, static_cast<int>(GW) - 1);
            int sy = std::clamp(static_cast<int>(y) - kDy, 0, static_cast<int>(GH) - 1);
            uint8_t v = scene_dark_at(sx, sy);
            size_t o = (static_cast<size_t>(y) * GW + x) * 3u;
            dark_small.pixels[o + 0] = v;
            dark_small.pixels[o + 1] = v;
            dark_small.pixels[o + 2] = v;
        }
    }

    auto gm = fb::compute_hdr_gain_map(sdr, dark_small, 2.0, raw0_small, /*is_film_lut=*/true);
    assert(gm.used_bracket == true);
    assert(gm.shift_x == kDx && gm.shift_y == kDy);
    assert(!gm.gray.empty());
    assert(gm.max_stops >= 0.8f && gm.max_stops <= 1.65f);

    // Recover the grille at its 0 EV position with bright pixels on both sides.
    for (size_t y = 19; y <= 29; ++y) {
        assert(gm.gray[y * GW + 45u] < 50u);
        assert(gm.gray[y * GW + 44u] > 200u);
        assert(gm.gray[y * GW + 46u] > 200u);
    }
    // Black doorframe RIGHT NEXT to the lamp (x=35 vs x=36!) MUST stay strictly 0 (zero halo bleed!)
    assert(gm.gray[static_cast<size_t>(24) * GW + 35u] == 0u);
    assert(gm.gray[static_cast<size_t>(24) * GW + 30u] == 0u);
    assert(gm.gray[static_cast<size_t>(24) * GW + 52u] == 0u);

    // The JPEG encoder sees the stamped image, but the gain map must still
    // match the original unstamped result exactly.
    const auto guide = fb::make_hdr_guide(sdr, dark_small, 2.0);
    fb::DateStampRect ds_rect{};
    const bool ok = fb::apply_quartz_date_stamp(sdr, "'26 12 19", &ds_rect);
    assert(ok && ds_rect.valid());
    const auto snapshot = fb::compute_hdr_gain_map_from_guide(guide, dark_small, 2.0, raw0_small, true);
    assert(snapshot.gray == gm.gray && snapshot.max_stops == gm.max_stops);
    // Fill a fake high gain under the date stamp ROI and verify suppression zeroes it cleanly
    for (size_t i = 0; i < gm.gray.size(); ++i) gm.gray[i] = 220u;
    fb::suppress_gain_map_rect(gm, sdr.w, sdr.h, ds_rect.x0, ds_rect.y0, ds_rect.x1, ds_rect.y1);
    const int cx = (ds_rect.x0 + ds_rect.x1) / 2;
    const int cy = (ds_rect.y0 + ds_rect.y1) / 2;
    const uint32_t gcx = static_cast<uint32_t>(cx) * GW / sdr.w;
    const uint32_t gcy = static_cast<uint32_t>(cy) * GH / sdr.h;
    assert(gm.gray[static_cast<size_t>(gcy) * GW + gcx] == 0u);
    // Top-left corner far from date stamp stays untouched
    assert(gm.gray[2u * GW + 2u] == 220u);
}

static void test_date_stamp_no_bloom_and_roi_adapt() {
    auto make_bg = [](uint8_t r, uint8_t g, uint8_t b) {
        fb::RgbImage img;
        img.w = 640;
        img.h = 480;
        img.pixels.resize(static_cast<size_t>(img.w) * img.h * 3u);
        for (size_t i = 0; i < static_cast<size_t>(img.w) * img.h; ++i) {
            img.pixels[i * 3 + 0] = r;
            img.pixels[i * 3 + 1] = g;
            img.pixels[i * 3 + 2] = b;
        }
        return img;
    };

    // 1. Dark background: retro orange-red digits, zero bloom outside bounding rect
    auto dark_img = make_bg(25, 25, 25);
    fb::DateStampRect r_dark{};
    assert(fb::apply_quartz_date_stamp(dark_img, "'26 12 19", &r_dark));
    assert(r_dark.valid());

    // Pixels outside rect must be 100% untouched (zero glow bloom leakage)
    for (int y = std::max(0, r_dark.y0 - 12); y < r_dark.y0; ++y) {
        for (int x = std::max(0, r_dark.x0 - 12); x < std::min(static_cast<int>(dark_img.w), r_dark.x1 + 12); ++x) {
            size_t o = (static_cast<size_t>(y) * dark_img.w + static_cast<size_t>(x)) * 3u;
            assert(dark_img.pixels[o + 0] == 25u && dark_img.pixels[o + 1] == 25u && dark_img.pixels[o + 2] == 25u);
        }
    }

    int dark_peak_r = 0, dark_peak_g = 0;
    for (int y = r_dark.y0; y < r_dark.y1; ++y) {
        for (int x = r_dark.x0; x < r_dark.x1; ++x) {
            size_t o = (static_cast<size_t>(y) * dark_img.w + static_cast<size_t>(x)) * 3u;
            if (static_cast<int>(dark_img.pixels[o + 0]) > dark_peak_r) {
                dark_peak_r = dark_img.pixels[o + 0];
                dark_peak_g = dark_img.pixels[o + 1];
            }
        }
    }
    assert(dark_peak_r >= 210 && dark_peak_g >= 55);  // vivid orange-red on dark background

    // 2. Bright warm wood background: automatically shifts to deep vermilion-crimson for contrast
    auto wood_img = make_bg(235, 205, 145);
    fb::DateStampRect r_wood{};
    assert(fb::apply_quartz_date_stamp(wood_img, "'26 12 19", &r_wood));
    assert(r_wood.valid());

    int wood_ink_r = 255, wood_ink_g = 255, wood_ink_b = 255;
    int max_rb_diff = -1;
    for (int y = r_wood.y0; y < r_wood.y1; ++y) {
        for (int x = r_wood.x0; x < r_wood.x1; ++x) {
            size_t o = (static_cast<size_t>(y) * wood_img.w + static_cast<size_t>(x)) * 3u;
            int pr = wood_img.pixels[o + 0];
            int pg = wood_img.pixels[o + 1];
            int pb = wood_img.pixels[o + 2];
            if (pr - pb > max_rb_diff && pg < 120) {
                max_rb_diff = pr - pb;
                wood_ink_r = pr;
                wood_ink_g = pg;
                wood_ink_b = pb;
            }
        }
    }
    assert(max_rb_diff >= 130);
    assert(wood_ink_r < dark_peak_r);  // deeper crimson than on dark bg
    assert(wood_ink_g < 65 && wood_ink_b < 55);

    // 3. Date Stamp HDR LED glow injection:
    //    (a) On a pure dark scene (empty Gain Map), inject_date_stamp_hdr_glow creates a glowing LED Gain Map!
    assert(!r_dark.core_mask.empty());
    fb::GainMapResult gm_empty;
    fb::inject_date_stamp_hdr_glow(gm_empty, dark_img.w, dark_img.h,
                                   r_dark.core_mask.data(),
                                   r_dark.mask_x0, r_dark.mask_y0,
                                   r_dark.mask_w, r_dark.mask_h,
                                   r_dark.bg_luma);
    assert(!gm_empty.gray.empty());
    assert(gm_empty.max_stops >= 1.15f && gm_empty.max_stops <= 1.30f);
    assert(gm_empty.gray[0] == 0u);  // far from date stamp stays 0
    uint8_t peak_led = 0;
    for (uint8_t v : gm_empty.gray) peak_led = std::max(peak_led, v);
    assert(peak_led >= 220u);  // crisp 7-segment strokes emit strong HDR LED glow

    //    (b) On an existing scene Gain Map with lower max_stops (0.80), existing scene pixels are rescaled
    //        proportionally so scene headroom stays 0.80 stops while date digits reach ~1.25 stops!
    fb::GainMapResult gm_scene;
    gm_scene.w = 160u;
    gm_scene.h = 120u;
    gm_scene.max_stops = 0.80f;
    gm_scene.gray.assign(160u * 120u, 0u);
    gm_scene.gray[10u * 160u + 10u] = 255u;  // 0.80 stops scene lamp at top-left
    fb::inject_date_stamp_hdr_glow(gm_scene, dark_img.w, dark_img.h,
                                   r_dark.core_mask.data(),
                                   r_dark.mask_x0, r_dark.mask_y0,
                                   r_dark.mask_w, r_dark.mask_h,
                                   r_dark.bg_luma);
    assert(gm_scene.max_stops >= 1.20f);
    // Top-left lamp effective stops = (gray / 255) * max_stops MUST still equal ~0.80 stops!
    const float lamp_stops = (static_cast<float>(gm_scene.gray[10u * 160u + 10u]) / 255.0f) * gm_scene.max_stops;
    assert(std::abs(lamp_stops - 0.80f) < 0.02f);
}

static void test_fast_guided_filter_large_820x616() {
    // Check both the full-scale bracket filter and the subsampled path.
    const uint32_t W = 820u, H = 616u;
    const size_t N = static_cast<size_t>(W) * H;
    std::vector<float> guide(N, 0.08f);
    std::vector<float> src(N, 0.0f);
    for (uint32_t y = 100u; y < 500u; ++y) {
        for (uint32_t x = 410u; x < 750u; ++x) {
            guide[static_cast<size_t>(y) * W + x] = 0.98f;
            src[static_cast<size_t>(y) * W + x] = 1.50f;
        }
    }
    for (int radius : {2, 3, 6}) {
        auto out = fb::hdr_detail::guided_filter_gray(guide, src, W, H, radius, radius == 2 ? 0.001f : 0.003f);
        assert(out.size() == N);
        assert(std::abs(out[300u * W + 580u] - 1.50f) < 0.02f);
        // At radius 6 the bilinear upsample mixes coefficients across the
        // boundary. Limit the adjacent pixel to 5% of the 1.5-stop step.
        const float edge_limit = radius == 6 ? 0.05f * 1.50f : 0.05f;
        assert(out[300u * W + 409u] < edge_limit);
        assert(out[300u * W + 410u] > 1.50f - edge_limit);
        assert(out[300u * W + 405u] < 0.01f);
    }
}

int main() {
    test_gain_map_bracket_and_fallback();
    test_iso21496_mpf_xmp_binary_container();
    test_ppm_and_hdr_raw_diag();
    test_hdr_isp_calibration_and_auto_skip();
    test_hdr_handheld_shift_guided_edge_and_stamp_suppress();
    test_date_stamp_no_bloom_and_roi_adapt();
    test_fast_guided_filter_large_820x616();
    std::cout << "hdr_tests PASSED\n";
    return 0;
}
