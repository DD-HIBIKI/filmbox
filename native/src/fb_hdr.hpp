#pragma once
// FilmBox Native — ISO 21496-1 + CIPA MPF + Ultra HDR (hdrgm) Gain Map Engine.
// Pure portable C++20 (zero external dependencies) — generates native HDR JPEGs
// recognized by Apple iOS 18+ iPhone Photos, macOS Preview, Android Google Photos,
// and Chrome, while remaining 100% backward-compatible with standard SDR viewers.

#include "fb_geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace fb {

struct GainMapResult {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> gray;  // w * h single-channel 8-bit gain map
    float max_stops = 0.0f;     // log2 headroom (e.g. 1.5 .. 2.5 stops)
    float mean_gain = 0.0f;     // average pixel value (0..255) for telemetry
    bool used_bracket = false;  // true if computed from real -2 EV physical sensor bracket
};

namespace hdr_detail {

inline constexpr float kHdrOffset = 0.015625f;  // 1/64 per ISO 21496-1 / Ultra HDR best practice

inline const std::array<float, 256> &srgb_to_linear_lut() noexcept {
    static const std::array<float, 256> tbl = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            double c = static_cast<double>(i) / 255.0;
            double lin = (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
            t[static_cast<size_t>(i)] = static_cast<float>(lin);
        }
        return t;
    }();
    return tbl;
}

inline float smoothstep(float edge0, float edge1, float x) noexcept {
    float t = std::clamp((x - edge0) / std::max(1e-6f, edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline void box_blur_gray(std::vector<uint8_t> &img, uint32_t w, uint32_t h, int radius) {
    if (radius <= 0 || w < 3 || h < 3) return;
    const int wi = static_cast<int>(w);
    const int hi = static_cast<int>(h);
    const int ksize = 2 * radius + 1;
    const int half = ksize / 2;
    std::vector<uint8_t> tmp(img.size());

    // Horizontal pass
    for (int y = 0; y < hi; ++y) {
        const uint8_t *srow = img.data() + static_cast<size_t>(y) * w;
        uint8_t *drow = tmp.data() + static_cast<size_t>(y) * w;
        int acc = static_cast<int>(srow[0]) * (radius + 1);
        for (int dx = 1; dx <= radius; ++dx) acc += srow[std::min(dx, wi - 1)];
        for (int x = 0; x < wi; ++x) {
            drow[x] = static_cast<uint8_t>((acc + half) / ksize);
            acc += static_cast<int>(srow[std::min(x + radius + 1, wi - 1)]) -
                   static_cast<int>(srow[std::max(x - radius, 0)]);
        }
    }
    // Vertical pass
    for (int x = 0; x < wi; ++x) {
        int acc = static_cast<int>(tmp[static_cast<size_t>(x)]) * (radius + 1);
        for (int dy = 1; dy <= radius; ++dy) {
            acc += tmp[static_cast<size_t>(std::min(dy, hi - 1)) * w + static_cast<size_t>(x)];
        }
        for (int y = 0; y < hi; ++y) {
            img[static_cast<size_t>(y) * w + static_cast<size_t>(x)] =
                static_cast<uint8_t>((acc + half) / ksize);
            acc += static_cast<int>(tmp[static_cast<size_t>(std::min(y + radius + 1, hi - 1)) * w + static_cast<size_t>(x)]) -
                   static_cast<int>(tmp[static_cast<size_t>(std::max(y - radius, 0)) * w + static_cast<size_t>(x)]);
        }
    }
}

inline void push_u16_be(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void push_u32_be(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void push_i32_be(std::vector<uint8_t> &out, int32_t v) {
    push_u32_be(out, static_cast<uint32_t>(v));
}

inline void append_str(std::vector<uint8_t> &out, const std::string &s) {
    out.insert(out.end(), s.begin(), s.end());
}

inline void append_marker(std::vector<uint8_t> &out, uint8_t marker_code, const std::vector<uint8_t> &payload) {
    out.push_back(0xFFu);
    out.push_back(marker_code);
    push_u16_be(out, static_cast<uint16_t>(payload.size() + 2u));
    out.insert(out.end(), payload.begin(), payload.end());
}

// Find byte offset immediately after SOI (FF D8) and optional leading APP0 JFIF (FF E0) marker.
inline size_t jpeg_metadata_insert_pos(const std::vector<uint8_t> &jpg) {
    if (jpg.size() < 4u || jpg[0] != 0xFFu || jpg[1] != 0xD8u) return 0u;
    size_t pos = 2u;
    if (pos + 4u <= jpg.size() && jpg[pos] == 0xFFu && jpg[pos + 1] == 0xE0u) {
        uint16_t seg_len = static_cast<uint16_t>((static_cast<uint16_t>(jpg[pos + 2]) << 8) | jpg[pos + 3]);
        if (seg_len >= 2u && pos + 2u + seg_len <= jpg.size()) {
            pos += 2u + seg_len;
        }
    }
    return pos;
}

inline std::vector<uint8_t> build_iso21496_primary_payload() {
    // ISO/TS 21496-1 primary image APP2 version marker:
    //   28 B URN + NUL, u16 BE min_version=0, u16 BE writer_version=0  (32 bytes payload)
    static constexpr char kUrn[] = "urn:iso:std:iso:ts:21496:-1";
    std::vector<uint8_t> p;
    p.reserve(32u);
    p.insert(p.end(), kUrn, kUrn + sizeof(kUrn));  // includes trailing NUL (28 bytes)
    push_u16_be(p, 0u);  // minimum_version
    push_u16_be(p, 0u);  // writer_version
    return p;
}

inline std::vector<uint8_t> build_iso21496_gainmap_payload(float max_stops) {
    // ISO/TS 21496-1 full gain map APP2 metadata (single-channel grayscale, use_base_colour_space=1):
    //   28 B URN + NUL
    //   u16 BE minimum_version = 0
    //   u16 BE writer_version  = 0
    //   u8     flags           = 0x40 (bit7=0 single-ch, bit6=1 use_base_colour_space, bits5..0=0)
    //   u32/u32 base_hdr_headroom      = 0 / 1   (SDR base)
    //   u32/u32 alternate_hdr_headroom = round(max_stops * 1e6) / 1000000
    //   Channel 0 (5 rationals = 40 B):
    //     i32/u32 gain_map_min     = 0 / 1
    //     i32/u32 gain_map_max     = round(max_stops * 1e6) / 1000000
    //     u32/u32 gamma            = 1 / 1
    //     i32/u32 base_offset      = 1 / 64  (0.015625)
    //     i32/u32 alternate_offset = 1 / 64  (0.015625)
    // Total payload = 89 bytes (+ 2 length bytes = 91 = 0x005B).
    static constexpr char kUrn[] = "urn:iso:std:iso:ts:21496:-1";
    const uint32_t kDen = 1000000u;
    const float clamped = std::clamp(max_stops, 0.25f, 4.0f);
    const uint32_t max_num = static_cast<uint32_t>(std::lround(static_cast<double>(clamped) * kDen));

    std::vector<uint8_t> p;
    p.reserve(89u);
    p.insert(p.end(), kUrn, kUrn + sizeof(kUrn));  // 28 bytes including NUL
    push_u16_be(p, 0u);          // minimum_version
    push_u16_be(p, 0u);          // writer_version
    p.push_back(0x40u);          // flags: single-channel, use_base_colour_space=true
    push_u32_be(p, 0u);          // base_hdr_headroom_n
    push_u32_be(p, 1u);          // base_hdr_headroom_d
    push_u32_be(p, max_num);     // alternate_hdr_headroom_n
    push_u32_be(p, kDen);        // alternate_hdr_headroom_d

    // Channel 0
    push_i32_be(p, 0);                            // gain_map_min_n
    push_u32_be(p, 1u);                           // gain_map_min_d
    push_i32_be(p, static_cast<int32_t>(max_num));// gain_map_max_n
    push_u32_be(p, kDen);                         // gain_map_max_d
    push_u32_be(p, 1u);                           // gamma_n
    push_u32_be(p, 1u);                           // gamma_d
    push_i32_be(p, 1);                            // base_offset_n (1/64 = 0.015625)
    push_u32_be(p, 64u);                          // base_offset_d
    push_i32_be(p, 1);                            // alternate_offset_n (1/64 = 0.015625)
    push_u32_be(p, 64u);                          // alternate_offset_d
    return p;
}

inline std::vector<uint8_t> build_primary_xmp_payload(size_t gainmap_jpeg_size) {
    static constexpr char kXmpHdr[] = "http://ns.adobe.com/xap/1.0/";
    std::string xml =
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"FilmBox UltraHDR\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\" "
        "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" "
        "xmlns:Container=\"http://ns.google.com/photos/1.0/container/\" "
        "xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\" "
        "hdrgm:Version=\"1.0\">"
        "<Container:Directory><rdf:Seq>"
        "<rdf:li rdf:parseType=\"Resource\">"
        "<Container:Item Item:Semantic=\"Primary\" Item:Mime=\"image/jpeg\"/>"
        "</rdf:li>"
        "<rdf:li rdf:parseType=\"Resource\">"
        "<Container:Item Item:Semantic=\"GainMap\" Item:Mime=\"image/jpeg\" "
        "Item:Length=\"" + std::to_string(gainmap_jpeg_size) + "\"/>"
        "</rdf:li>"
        "</rdf:Seq></Container:Directory>"
        "</rdf:Description></rdf:RDF></x:xmpmeta>";

    std::vector<uint8_t> p;
    p.reserve(sizeof(kXmpHdr) + xml.size());
    p.insert(p.end(), kXmpHdr, kXmpHdr + sizeof(kXmpHdr));  // includes NUL
    append_str(p, xml);
    return p;
}

inline std::vector<uint8_t> build_gainmap_xmp_payload(float max_stops) {
    static constexpr char kXmpHdr[] = "http://ns.adobe.com/xap/1.0/";
    char max_buf[32];
    std::snprintf(max_buf, sizeof(max_buf), "%.6f", static_cast<double>(std::clamp(max_stops, 0.25f, 4.0f)));
    std::string xml =
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"FilmBox UltraHDR\">"
        "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\" "
        "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" "
        "hdrgm:Version=\"1.0\" "
        "hdrgm:GainMapMin=\"0\" "
        "hdrgm:GainMapMax=\"" + std::string(max_buf) + "\" "
        "hdrgm:Gamma=\"1\" "
        "hdrgm:OffsetSDR=\"0.015625\" "
        "hdrgm:OffsetHDR=\"0.015625\" "
        "hdrgm:HDRCapacityMin=\"0\" "
        "hdrgm:HDRCapacityMax=\"" + std::string(max_buf) + "\" "
        "hdrgm:BaseRenditionIsHDR=\"False\"/>"
        "</rdf:RDF></x:xmpmeta>";

    std::vector<uint8_t> p;
    p.reserve(sizeof(kXmpHdr) + xml.size());
    p.insert(p.end(), kXmpHdr, kXmpHdr + sizeof(kXmpHdr));  // includes NUL
    append_str(p, xml);
    return p;
}

inline std::vector<uint8_t> build_mpf_payload(uint32_t primary_size,
                                              uint32_t gainmap_size,
                                              uint32_t gainmap_rel_offset) {
    // CIPA DC-007 MPF APP2 payload (86 bytes total):
    //   "MPF\0" (4 B) + TIFF BE header (8 B) + IFD count(2) + 3 entries(36) + nextIFD(4) + 2 MPEntries(32)
    std::vector<uint8_t> p;
    p.reserve(86u);
    p.push_back('M'); p.push_back('P'); p.push_back('F'); p.push_back(0x00u);

    // Big-endian TIFF header (offset 0 for all MPF offsets!)
    p.push_back('M'); p.push_back('M');
    push_u16_be(p, 0x002Au);
    push_u32_be(p, 8u);  // IFD0 offset

    // IFD0: 3 tags
    push_u16_be(p, 3u);

    // Tag 0xB000: MPFVersion = "0100" (UNDEFINED, count 4, inline)
    push_u16_be(p, 0xB000u);
    push_u16_be(p, 7u);
    push_u32_be(p, 4u);
    p.push_back('0'); p.push_back('1'); p.push_back('0'); p.push_back('0');

    // Tag 0xB001: NumberOfImages = 2 (LONG, count 1, inline)
    push_u16_be(p, 0xB001u);
    push_u16_be(p, 4u);
    push_u32_be(p, 1u);
    push_u32_be(p, 2u);

    // Tag 0xB002: MPEntry (UNDEFINED, count 32, offset = 50 from TIFF header)
    push_u16_be(p, 0xB002u);
    push_u16_be(p, 7u);
    push_u32_be(p, 32u);
    push_u32_be(p, 50u);

    // Next IFD offset = 0
    push_u32_be(p, 0u);

    // MPEntry 0: Primary baseline SDR image
    push_u32_be(p, 0x00030000u);
    push_u32_be(p, primary_size);
    push_u32_be(p, 0u);
    push_u32_be(p, 0u);

    // MPEntry 1: Secondary Gain Map image
    push_u32_be(p, 0x00000000u);
    push_u32_be(p, gainmap_size);
    push_u32_be(p, gainmap_rel_offset);
    push_u32_be(p, 0u);
    return p;
}

}  // namespace hdr_detail

// Compute an anti-ghosted 1/4-scale grayscale HDR Gain Map from the final graded SDR image
// and an optional real physical -2 EV dark bracket frame (`dark_small`, cropped to match `sdr_full`).
// If `dark_small` is empty (e.g., ultra-bright 100us daylight or bracket skipped), falls back
// gracefully to clean specular highlight shoulder expansion so Ultra HDR never fails capture.
inline GainMapResult compute_hdr_gain_map(const RgbImage &sdr_full,
                                          const RgbImage &dark_small,
                                          double actual_stops) {
    GainMapResult res;
    if (sdr_full.empty()) return res;

    const bool has_bracket = (!dark_small.empty() && actual_stops >= 0.6);
    const uint32_t gw = has_bracket ? dark_small.w : std::max<uint32_t>(32u, sdr_full.w / 4u);
    const uint32_t gh = has_bracket ? dark_small.h : std::max<uint32_t>(24u, sdr_full.h / 4u);
    res.w = gw;
    res.h = gh;
    res.used_bracket = has_bracket;

    const auto &lin = hdr_detail::srgb_to_linear_lut();
    const size_t total = static_cast<size_t>(gw) * gh;
    std::vector<float> log2_gain(total, 0.0f);

    const double exp_ratio = has_bracket ? std::pow(2.0, std::clamp(actual_stops, 0.6, 3.0)) : 1.0;
    const float kCapStops = has_bracket ? std::clamp(static_cast<float>(actual_stops) + 0.35f, 1.5f, 2.6f) : 1.45f;

    const uint8_t *sbase = sdr_full.pixels.data();
    const size_t sstride = static_cast<size_t>(sdr_full.w) * 3u;

    std::array<float, 4> thread_peaks{0.0f, 0.0f, 0.0f, 0.0f};
    auto band_worker = [&](int tid, uint32_t gy0, uint32_t gy1) {
        float local_peak = 0.0f;
        for (uint32_t gy = gy0; gy < gy1; ++gy) {
            // Fast 2x2 center sample inside each 4x4 block (4x faster than full 16-pixel box,
            // and followed by 2-pass smooth box blur so noise is completely averaged out!).
            const uint32_t sy0 = static_cast<uint32_t>(static_cast<uint64_t>(gy) * sdr_full.h / gh);
            const uint32_t sy1 = std::min(sdr_full.h - 1u, sy0 + (sdr_full.h / gh) / 2u);
            const uint8_t *srow0 = sbase + static_cast<size_t>(sy0) * sstride;
            const uint8_t *srow1 = sbase + static_cast<size_t>(sy1) * sstride;
            const uint32_t x_step_half = (sdr_full.w / gw) / 2u;

            for (uint32_t gx = 0; gx < gw; ++gx) {
                const uint32_t sx0 = static_cast<uint32_t>(static_cast<uint64_t>(gx) * sdr_full.w / gw);
                const uint32_t sx1 = std::min(sdr_full.w - 1u, sx0 + x_step_half);
                const uint8_t *p00 = srow0 + static_cast<size_t>(sx0) * 3u;
                const uint8_t *p10 = srow0 + static_cast<size_t>(sx1) * 3u;
                const uint8_t *p01 = srow1 + static_cast<size_t>(sx0) * 3u;
                const uint8_t *p11 = srow1 + static_cast<size_t>(sx1) * 3u;

                const uint8_t r8 = static_cast<uint8_t>((static_cast<uint32_t>(p00[0]) + p10[0] + p01[0] + p11[0] + 2u) >> 2);
                const uint8_t g8 = static_cast<uint8_t>((static_cast<uint32_t>(p00[1]) + p10[1] + p01[1] + p11[1] + 2u) >> 2);
                const uint8_t b8 = static_cast<uint8_t>((static_cast<uint32_t>(p00[2]) + p10[2] + p01[2] + p11[2] + 2u) >> 2);
                const float lr = lin[r8];
                const float lg = lin[g8];
                const float lb = lin[b8];
                const float y_sdr = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
                const float max_sdr = std::max({lr, lg, lb});
                const float hi_driver = std::max(y_sdr, max_sdr * 0.92f);

                float g_stops = 0.0f;
                if (has_bracket) {
                    const float w_hi = hdr_detail::smoothstep(0.28f, 0.72f, hi_driver);
                    if (w_hi > 0.001f) {
                        const uint8_t *dp = dark_small.pixels.data() + (static_cast<size_t>(gy) * gw + gx) * 3u;
                        const float dlr = lin[dp[0]];
                        const float dlg = lin[dp[1]];
                        const float dlb = lin[dp[2]];
                        const float y_dark = 0.2126f * dlr + 0.7152f * dlg + 0.0722f * dlb;
                        const float max_dark = std::max({dlr, dlg, dlb});
                        const float y_hdr = std::max(y_sdr, std::max(y_dark, max_dark * 0.85f) * static_cast<float>(exp_ratio));
                        const float raw_stops = std::log2((y_hdr + hdr_detail::kHdrOffset) / (y_sdr + hdr_detail::kHdrOffset));
                        const float spec_floor = hdr_detail::smoothstep(0.76f, 0.99f, hi_driver) * 0.65f;
                        g_stops = std::clamp(std::max(raw_stops, spec_floor) * w_hi, 0.0f, kCapStops);
                    }
                } else {
                    const float w_hi = hdr_detail::smoothstep(0.45f, 0.98f, hi_driver);
                    g_stops = w_hi * w_hi * kCapStops;
                }

                log2_gain[static_cast<size_t>(gy) * gw + gx] = g_stops;
                if (g_stops > local_peak) local_peak = g_stops;
            }
        }
        thread_peaks[static_cast<size_t>(tid)] = local_peak;
    };

    if (gh < 64u) {
        band_worker(0, 0, gh);
    } else {
        std::array<std::thread, 3> pool;
        for (int t = 0; t < 3; ++t) {
            uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(t) * gh / 4u);
            uint32_t y1 = static_cast<uint32_t>(static_cast<uint64_t>(t + 1) * gh / 4u);
            pool[static_cast<size_t>(t)] = std::thread(band_worker, t, y0, y1);
        }
        band_worker(3, static_cast<uint32_t>(static_cast<uint64_t>(3) * gh / 4u), gh);
        for (auto &th : pool) th.join();
    }
    float peak_log2 = std::max({thread_peaks[0], thread_peaks[1], thread_peaks[2], thread_peaks[3]});

    // Choose headroom cleanly (at least 1.25 stops so quantization scale stays clean & iOS activates HDR)
    const float max_stops = std::clamp(std::max(1.25f, peak_log2), 1.25f, kCapStops);
    res.max_stops = max_stops;

    res.gray.resize(total);
    const float inv_max = 255.0f / max_stops;
    uint64_t sum = 0;
    for (size_t i = 0; i < total; ++i) {
        int q = static_cast<int>(std::lround(log2_gain[i] * inv_max));
        uint8_t v = static_cast<uint8_t>(std::clamp(q, 0, 255));
        res.gray[i] = v;
        sum += v;
    }

    // 2-pass smooth box blur (radius 2 on 820x616) for artifact-free OLED highlight bloom transitions
    const int blur_r = (gw >= 400u) ? 2 : 1;
    hdr_detail::box_blur_gray(res.gray, gw, gh, blur_r);
    hdr_detail::box_blur_gray(res.gray, gw, gh, blur_r);

    res.mean_gain = total > 0 ? (static_cast<float>(sum) / static_cast<float>(total)) : 0.0f;
    return res;
}

// Assemble a fully compliant dual-standard ISO 21496-1 + CIPA MPF + Ultra HDR (hdrgm) JPEG
// from an encoded SDR primary JPEG and an encoded grayscale Gain Map JPEG.
inline std::vector<uint8_t> assemble_ultrahdr_jpeg(const std::vector<uint8_t> &primary_jpg,
                                                   const std::vector<uint8_t> &gainmap_jpg,
                                                   float max_stops) {
    if (primary_jpg.size() < 4u || primary_jpg[0] != 0xFFu || primary_jpg[1] != 0xD8u ||
        gainmap_jpg.size() < 4u || gainmap_jpg[0] != 0xFFu || gainmap_jpg[1] != 0xD8u) {
        return primary_jpg;
    }

    // 1. Build decorated secondary Gain Map JPEG (inject APP1 hdrgm XMP + APP2 ISO 21496-1 full metadata)
    const size_t gm_ins = hdr_detail::jpeg_metadata_insert_pos(gainmap_jpg);
    const auto gm_xmp = hdr_detail::build_gainmap_xmp_payload(max_stops);
    const auto gm_iso = hdr_detail::build_iso21496_gainmap_payload(max_stops);

    std::vector<uint8_t> gm_final;
    gm_final.reserve(gainmap_jpg.size() + gm_xmp.size() + gm_iso.size() + 16u);
    gm_final.insert(gm_final.end(), gainmap_jpg.begin(), gainmap_jpg.begin() + static_cast<ptrdiff_t>(gm_ins));
    hdr_detail::append_marker(gm_final, 0xE1u, gm_xmp);
    hdr_detail::append_marker(gm_final, 0xE2u, gm_iso);
    gm_final.insert(gm_final.end(), gainmap_jpg.begin() + static_cast<ptrdiff_t>(gm_ins), gainmap_jpg.end());

    // 2. Compute exact primary size and MPF TIFF-header-relative offset to secondary Gain Map SOI!
    const size_t pri_ins = hdr_detail::jpeg_metadata_insert_pos(primary_jpg);
    const auto pri_xmp = hdr_detail::build_primary_xmp_payload(gm_final.size());
    const auto pri_iso = hdr_detail::build_iso21496_primary_payload();

    const size_t pri_xmp_seg_bytes = 4u + pri_xmp.size();
    const size_t pri_iso_seg_bytes = 4u + pri_iso.size();
    constexpr size_t kMpfPayloadBytes = 86u;
    constexpr size_t kMpfSegBytes = 4u + kMpfPayloadBytes;  // 90 bytes

    // Byte offset in final file where MPF's TIFF header ("MM\x00\x2a") begins:
    //   pri_ins + pri_xmp_seg_bytes + pri_iso_seg_bytes + 4 (FF E2 len) + 4 ("MPF\0")
    const size_t mpf_tiff_file_offset = pri_ins + pri_xmp_seg_bytes + pri_iso_seg_bytes + 8u;
    const size_t primary_total_bytes = primary_jpg.size() + pri_xmp_seg_bytes + pri_iso_seg_bytes + kMpfSegBytes;
    const uint32_t gainmap_rel_offset = static_cast<uint32_t>(primary_total_bytes - mpf_tiff_file_offset);

    const auto pri_mpf = hdr_detail::build_mpf_payload(static_cast<uint32_t>(primary_total_bytes),
                                                       static_cast<uint32_t>(gm_final.size()),
                                                       gainmap_rel_offset);

    // 3. Emit complete Ultra HDR JPEG: [Primary + XMP + ISO21496-1 + MPF] + [GainMap + XMP + ISO21496-1]
    std::vector<uint8_t> out;
    out.reserve(primary_total_bytes + gm_final.size());
    out.insert(out.end(), primary_jpg.begin(), primary_jpg.begin() + static_cast<ptrdiff_t>(pri_ins));
    hdr_detail::append_marker(out, 0xE1u, pri_xmp);
    hdr_detail::append_marker(out, 0xE2u, pri_iso);
    hdr_detail::append_marker(out, 0xE2u, pri_mpf);
    out.insert(out.end(), primary_jpg.begin() + static_cast<ptrdiff_t>(pri_ins), primary_jpg.end());
    out.insert(out.end(), gm_final.begin(), gm_final.end());
    return out;
}

}  // namespace fb
