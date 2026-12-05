#pragma once
// FilmBox Native — zero-dependency ISO/IEC 18004 QR Code encoder (Byte mode, ECC-L, Versions 1..6).
// Encodes up to 134 bytes (plenty for http://<LAN-IP>:8765/?key=<token>) into a crisp 1-bit module grid.

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace fb {

struct QrCode {
    int version = 0;
    int size = 0;                 // 21, 25, 29, 33, 37, or 41
    std::vector<uint8_t> modules; // size * size: 1 = dark, 0 = light

    bool at(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y) * size + x] != 0;
    }
};

namespace qr_detail {

struct VersionSpec {
    int ver;
    int size;
    int total_data_cw;
    int num_blocks;
    int data_per_block;
    int ec_per_block;
    int align_pos;  // 0 for V1, else single alignment center coord (6, align_pos)
};

// Standard ISO/IEC 18004 Table 9 parameters for ECC Level L, Versions 1..6.
inline constexpr std::array<VersionSpec, 6> kSpecs{{
    {1, 21,  19, 1, 19,  7,  0},
    {2, 25,  34, 1, 34, 10, 18},
    {3, 29,  55, 1, 55, 15, 22},
    {4, 33,  80, 1, 80, 20, 26},
    {5, 37, 108, 1, 108, 26, 30},
    {6, 41, 136, 2, 68, 18, 34},
}};

inline uint8_t gf_mul(uint8_t a, uint8_t b) noexcept {
    uint8_t res = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) res ^= a;
        bool hi = (a & 0x80u) != 0;
        a = static_cast<uint8_t>(a << 1);
        if (hi) a ^= 0x1Du;  // primitive poly 0x11D
        b >>= 1;
    }
    return res;
}

inline std::vector<uint8_t> rs_generator(int degree) {
    std::vector<uint8_t> poly(static_cast<size_t>(degree), 0);
    poly.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            poly[static_cast<size_t>(j)] = gf_mul(poly[static_cast<size_t>(j)], root);
            if (j + 1 < degree) {
                poly[static_cast<size_t>(j)] ^= poly[static_cast<size_t>(j + 1)];
            }
        }
        root = gf_mul(root, 2);
    }
    return poly;
}

inline std::vector<uint8_t> rs_remainder(const uint8_t *data, int len, int ec_len) {
    auto gen = rs_generator(ec_len);
    std::vector<uint8_t> rem(static_cast<size_t>(ec_len), 0);
    for (int i = 0; i < len; ++i) {
        uint8_t factor = static_cast<uint8_t>(data[i] ^ rem[0]);
        for (int j = 0; j + 1 < ec_len; ++j) rem[static_cast<size_t>(j)] = rem[static_cast<size_t>(j + 1)];
        rem[static_cast<size_t>(ec_len - 1)] = 0;
        for (int j = 0; j < ec_len; ++j) {
            rem[static_cast<size_t>(j)] ^= gf_mul(gen[static_cast<size_t>(j)], factor);
        }
    }
    return rem;
}

inline void append_bits(std::vector<uint8_t> &bits, uint32_t val, int count) {
    for (int i = count - 1; i >= 0; --i) {
        bits.push_back(static_cast<uint8_t>((val >> i) & 1u));
    }
}

inline bool mask_bit(int mask, int x, int y) noexcept {
    switch (mask) {
        case 0: return ((x + y) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((x + y) % 3) == 0;
        case 4: return (((y / 2) + (x / 3)) % 2) == 0;
        case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
        case 6: return ((((x * y) % 2) + ((x * y) % 3)) % 2) == 0;
        case 7: return ((((x + y) % 2) + ((x * y) % 3)) % 2) == 0;
    }
    return false;
}

inline uint16_t format_bits_ecc_l(int mask) noexcept {
    // ECC-L indicator = 01 (1)
    uint32_t data = static_cast<uint32_t>((1 << 3) | (mask & 7));
    uint32_t rem = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    }
    uint32_t bits = ((data << 10) | rem) ^ 0x5412u;
    return static_cast<uint16_t>(bits);
}

inline int compute_penalty(const std::vector<uint8_t> &m, int sz) noexcept {
    auto get = [&](int x, int y) -> uint8_t { return m[static_cast<size_t>(y) * sz + x]; };
    int penalty = 0;

    // Rule 1: 5+ consecutive same-color modules in rows/cols
    for (int y = 0; y < sz; ++y) {
        int run_r = 1, run_c = 1;
        for (int x = 1; x < sz; ++x) {
            if (get(x, y) == get(x - 1, y)) ++run_r;
            else { if (run_r >= 5) penalty += 3 + (run_r - 5); run_r = 1; }
            if (get(y, x) == get(y, x - 1)) ++run_c;
            else { if (run_c >= 5) penalty += 3 + (run_c - 5); run_c = 1; }
        }
        if (run_r >= 5) penalty += 3 + (run_r - 5);
        if (run_c >= 5) penalty += 3 + (run_c - 5);
    }

    // Rule 2: 2x2 blocks of same color
    for (int y = 0; y + 1 < sz; ++y) {
        for (int x = 0; x + 1 < sz; ++x) {
            uint8_t v = get(x, y);
            if (v == get(x + 1, y) && v == get(x, y + 1) && v == get(x + 1, y + 1)) {
                penalty += 3;
            }
        }
    }

    // Rule 3: finder-like patterns 10111010000 or 00001011101
    auto match_pat = [](uint32_t bits11) noexcept {
        return bits11 == 0x5D0u || bits11 == 0x05Du;
    };
    for (int y = 0; y < sz; ++y) {
        uint32_t hr = 0, hc = 0;
        for (int x = 0; x < sz; ++x) {
            hr = ((hr << 1) | get(x, y)) & 0x7FFu;
            hc = ((hc << 1) | get(y, x)) & 0x7FFu;
            if (x >= 10) {
                if (match_pat(hr)) penalty += 40;
                if (match_pat(hc)) penalty += 40;
            }
        }
    }

    // Rule 4: dark ratio balance
    int dark = 0;
    for (uint8_t v : m) dark += v;
    int total = sz * sz;
    int k = std::abs(dark * 20 - total * 10) / total;
    penalty += k * 10;
    return penalty;
}

}  // namespace qr_detail

inline QrCode encode_qr_text(std::string_view text) {
    using namespace qr_detail;
    const VersionSpec *spec = nullptr;
    for (const auto &s : kSpecs) {
        // Byte mode header = 4 bits mode + 8 bits len = 12 bits = 1.5 bytes -> max payload = total_data_cw - 2
        if (static_cast<int>(text.size()) <= s.total_data_cw - 2) {
            spec = &s;
            break;
        }
    }
    if (!spec) {
        throw std::runtime_error("QR payload exceeds Version 6 ECC-L capacity (134 bytes)");
    }

    // 1. Build data bitstream (Byte mode 0100)
    std::vector<uint8_t> bits;
    bits.reserve(static_cast<size_t>(spec->total_data_cw) * 8u);
    append_bits(bits, 0x4u, 4);
    append_bits(bits, static_cast<uint32_t>(text.size()), 8);
    for (unsigned char ch : text) append_bits(bits, ch, 8);
    const int cap_bits = spec->total_data_cw * 8;
    const int term = std::min(4, cap_bits - static_cast<int>(bits.size()));
    append_bits(bits, 0, term);
    while ((bits.size() % 8) != 0) bits.push_back(0);

    std::vector<uint8_t> data_cw;
    data_cw.reserve(static_cast<size_t>(spec->total_data_cw));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int k = 0; k < 8; ++k) b = static_cast<uint8_t>((b << 1) | bits[i + static_cast<size_t>(k)]);
        data_cw.push_back(b);
    }
    static constexpr uint8_t kPads[2] = {0xECu, 0x11u};
    int pad_i = 0;
    while (static_cast<int>(data_cw.size()) < spec->total_data_cw) {
        data_cw.push_back(kPads[pad_i++ & 1]);
    }

    // 2. Compute RS blocks and interleave (handles both 1-block V1..V5 and 2-block V6)
    std::vector<std::vector<uint8_t>> blocks_data(static_cast<size_t>(spec->num_blocks));
    std::vector<std::vector<uint8_t>> blocks_ec(static_cast<size_t>(spec->num_blocks));
    for (int b = 0; b < spec->num_blocks; ++b) {
        const uint8_t *ptr = data_cw.data() + static_cast<size_t>(b) * spec->data_per_block;
        blocks_data[static_cast<size_t>(b)].assign(ptr, ptr + spec->data_per_block);
        blocks_ec[static_cast<size_t>(b)] = rs_remainder(ptr, spec->data_per_block, spec->ec_per_block);
    }

    std::vector<uint8_t> final_cw;
    final_cw.reserve(static_cast<size_t>(spec->total_data_cw + spec->num_blocks * spec->ec_per_block));
    for (int i = 0; i < spec->data_per_block; ++i) {
        for (int b = 0; b < spec->num_blocks; ++b) final_cw.push_back(blocks_data[static_cast<size_t>(b)][static_cast<size_t>(i)]);
    }
    for (int i = 0; i < spec->ec_per_block; ++i) {
        for (int b = 0; b < spec->num_blocks; ++b) final_cw.push_back(blocks_ec[static_cast<size_t>(b)][static_cast<size_t>(i)]);
    }

    // 3. Draw function patterns on base matrix + track function mask
    const int sz = spec->size;
    std::vector<uint8_t> base(static_cast<size_t>(sz) * sz, 0);
    std::vector<uint8_t> is_func(static_cast<size_t>(sz) * sz, 0);

    auto set_func = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= sz || y >= sz) return;
        base[static_cast<size_t>(y) * sz + x] = dark ? 1 : 0;
        is_func[static_cast<size_t>(y) * sz + x] = 1;
    };

    auto draw_finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                bool dark = (dist != 2 && dist != 4);
                set_func(cx + dx, cy + dy, dark);
            }
        }
    };

    // Timing patterns first (finders overwrite ends)
    for (int i = 0; i < sz; ++i) {
        set_func(6, i, (i % 2) == 0);
        set_func(i, 6, (i % 2) == 0);
    }
    // 3 finder patterns + separators
    draw_finder(3, 3);
    draw_finder(sz - 4, 3);
    draw_finder(3, sz - 4);
    // Alignment pattern (Versions 2..6 have single center at (align_pos, align_pos))
    if (spec->align_pos > 0) {
        int a = spec->align_pos;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                set_func(a + dx, a + dy, dist != 1);
            }
        }
    }
    // Reserve format info strips + always-dark module at (8, sz - 8)
    for (int i = 0; i <= 8; ++i) {
        if (i != 6) {
            set_func(8, i, false);
            set_func(i, 8, false);
        }
    }
    for (int i = 0; i < 8; ++i) {
        set_func(sz - 1 - i, 8, false);
        if (i < 7) set_func(8, sz - 1 - i, false);
    }
    set_func(8, sz - 8, true);

    // 4. Place data + EC bits in standard zig-zag upward/downward 2-column traversal
    size_t bit_idx = 0;
    const size_t total_bits = final_cw.size() * 8u;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;  // skip vertical timing column
        bool upward = (((right + 1) & 2) == 0);
        for (int step = 0; step < sz; ++step) {
            int y = upward ? (sz - 1 - step) : step;
            for (int dx = 0; dx < 2; ++dx) {
                int x = right - dx;
                size_t idx = static_cast<size_t>(y) * sz + x;
                if (is_func[idx]) continue;
                bool dark = false;
                if (bit_idx < total_bits) {
                    dark = ((final_cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1u) != 0;
                    ++bit_idx;
                }
                base[idx] = dark ? 1 : 0;
            }
        }
    }

    // 5. Evaluate all 8 mask patterns and pick lowest ISO penalty
    int best_penalty = std::numeric_limits<int>::max();
    std::vector<uint8_t> best_modules;
    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> cand = base;
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                size_t idx = static_cast<size_t>(y) * sz + x;
                if (!is_func[idx] && mask_bit(mask, x, y)) {
                    cand[idx] ^= 1u;
                }
            }
        }
        // Write 15-bit format info (MSB bit 14 -> LSB bit 0)
        uint16_t fbits = format_bits_ecc_l(mask);
        auto set_fmt = [&](int x, int y, int bit_pos) {
            cand[static_cast<size_t>(y) * sz + x] = static_cast<uint8_t>((fbits >> bit_pos) & 1u);
        };
        // Copy 1: top-left around finder
        for (int i = 0; i <= 5; ++i) set_fmt(i, 8, 14 - i);
        set_fmt(7, 8, 8);
        set_fmt(8, 8, 7);
        set_fmt(8, 7, 6);
        for (int i = 0; i <= 5; ++i) set_fmt(8, 5 - i, 5 - i);
        // Copy 2: bottom-left col 8 (bits 14..8) & top-right row 8 (bits 7..0)
        for (int i = 0; i < 7; ++i) set_fmt(8, sz - 1 - i, 14 - i);
        for (int i = 0; i < 8; ++i) set_fmt(sz - 8 + i, 8, 7 - i);

        int pen = compute_penalty(cand, sz);
        if (pen < best_penalty) {
            best_penalty = pen;
            best_modules = std::move(cand);
        }
    }

    QrCode qr;
    qr.version = spec->ver;
    qr.size = sz;
    qr.modules = std::move(best_modules);
    return qr;
}

}  // namespace fb
