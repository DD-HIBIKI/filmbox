// Portable C++20 unit tests for fb_hdr.hpp (ISO 21496-1 + CIPA MPF + Ultra HDR Gain Map).
// Strictly parses back every binary JPEG marker, MPF TIFF-relative offset, ISO 21496-1
// rational header, and XMP Container:Directory Item:Length byte-for-byte.

#include "fb_hdr.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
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

int main() {
    test_gain_map_bracket_and_fallback();
    test_iso21496_mpf_xmp_binary_container();
    std::cout << "hdr_tests PASSED\n";
    return 0;
}
