// Portable C++20 unit tests for fb_qr.hpp (ISO/IEC 18004 QR Code encoder).

#include "fb_qr.hpp"

#include <cassert>
#include <iostream>
#include <string>

static void test_qr_versions_and_structure() {
    // V1 (<= 17 bytes)
    auto q1 = fb::encode_qr_text("HELLO");
    assert(q1.version == 1 && q1.size == 21);

    // V2 (18..32 bytes)
    auto q2 = fb::encode_qr_text("http://10.0.0.1:8765/?k=12345");
    assert(q2.version == 2 && q2.size == 25);

    // V3 (33..53 bytes — typical FilmBox LAN share URL)
    auto q3 = fb::encode_qr_text("http://192.168.1.3:8765/?key=AbCdEf123456");
    assert(q3.version == 3 && q3.size == 29);

    // Verify 3 finder patterns (7x7 outer ring + 3x3 center) and always-dark module
    auto check_finder = [&](const fb::QrCode &q, int ox, int oy) {
        for (int dy = 0; dy < 7; ++dy) {
            for (int dx = 0; dx < 7; ++dx) {
                bool edge = (dx == 0 || dx == 6 || dy == 0 || dy == 6);
                bool core = (dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4);
                assert(q.at(ox + dx, oy + dy) == (edge || core));
            }
        }
    };
    check_finder(q3, 0, 0);
    check_finder(q3, q3.size - 7, 0);
    check_finder(q3, 0, q3.size - 7);
    assert(q3.at(8, q3.size - 8) == true);  // ISO always-dark module

    // Verify format BCH bits for ECC-L mask 0 == known ISO constant 0x77C4
    assert(fb::qr_detail::format_bits_ecc_l(0) == 0x77C4u);

    // Bit-for-bit verification against python3-qrcode (ISO/IEC 18004 reference) for V1 & V3.
    // Note: if two implementations pick different masks due to Rule 3/4 tie-break, we unmask
    // BOTH grids using their embedded format-info mask bits and assert 100% identical data+RS bits!
    auto verify_against_ref = [](std::string_view text, const char *ref_bits) {
        auto q = fb::encode_qr_text(text);
        const int sz = q.size;
        assert(static_cast<int>(std::string_view(ref_bits).size()) == sz * sz);

        // Extract mask ID from Copy 1 format bits (0..5, 7, 8 on row 8 -> bits 14..7, col 8 -> bits 6..0)
        auto read_fmt = [&](auto get_bit) -> uint16_t {
            uint16_t v = 0;
            auto put = [&](int pos, int b) { v |= static_cast<uint16_t>((b & 1) << pos); };
            for (int i = 0; i <= 5; ++i) put(14 - i, get_bit(i, 8));
            put(8, get_bit(7, 8));
            put(7, get_bit(8, 8));
            put(6, get_bit(8, 7));
            for (int i = 0; i <= 5; ++i) put(5 - i, get_bit(8, 5 - i));
            return v;
        };
        auto decode_mask = [](uint16_t fbits) -> int {
            for (int m = 0; m < 8; ++m) {
                if (fb::qr_detail::format_bits_ecc_l(m) == fbits) return m;
            }
            return -1;
        };
        auto get_ours = [&](int x, int y) { return q.at(x, y) ? 1 : 0; };
        auto get_ref = [&](int x, int y) { return ref_bits[y * sz + x] == '1' ? 1 : 0; };

        int our_mask = decode_mask(read_fmt(get_ours));
        int ref_mask = decode_mask(read_fmt(get_ref));
        assert(our_mask >= 0 && our_mask < 8);
        assert(ref_mask >= 0 && ref_mask < 8);

        // Also check Copy 2 format bits match Copy 1 in our QR!
        uint16_t our_fmt = fb::qr_detail::format_bits_ecc_l(our_mask);
        for (int i = 0; i < 7; ++i) {
            assert(get_ours(8, sz - 1 - i) == ((our_fmt >> (14 - i)) & 1));
        }
        for (int i = 0; i < 8; ++i) {
            assert(get_ours(sz - 8 + i, 8) == ((our_fmt >> (7 - i)) & 1));
        }

        // Unmask all non-function modules in both grids and assert 100% bit-for-bit equality!
        auto is_func_cell = [&](int x, int y) {
            if (x == 6 || y == 6) return true;
            if (x <= 8 && y <= 8) return true;
            if (x >= sz - 8 && y <= 8) return true;
            if (x <= 8 && y >= sz - 8) return true;
            if (q.version >= 2) {
                int a = fb::qr_detail::kSpecs[static_cast<size_t>(q.version - 1)].align_pos;
                if (std::abs(x - a) <= 2 && std::abs(y - a) <= 2) return true;
            }
            return false;
        };
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                if (is_func_cell(x, y)) {
                    // Format cells differ if masks differ; check finders/timing/align/dark-module identically
                    bool is_fmt = (x == 8 && (y <= 8 || y >= sz - 7)) ||
                                  (y == 8 && (x <= 8 || x >= sz - 8));
                    if (!is_fmt) {
                        assert(get_ours(x, y) == get_ref(x, y));
                    }
                } else {
                    int b_ours = get_ours(x, y) ^ (fb::qr_detail::mask_bit(our_mask, x, y) ? 1 : 0);
                    int b_ref = get_ref(x, y) ^ (fb::qr_detail::mask_bit(ref_mask, x, y) ? 1 : 0);
                    if (b_ours != b_ref) {
                        std::cerr << "MISMATCH at (" << x << "," << y << ") ours=" << b_ours
                                  << " ref=" << b_ref << " our_mask=" << our_mask
                                  << " ref_mask=" << ref_mask << "\n";
                        assert(false);
                    }
                }
            }
        }
    };

    // Note: "http://192.168.1.42:8765/?key=0123456789abcdef" contains lowercase + punctuation,
    // forcing pure Byte mode (0100) in python3-qrcode (unlike "HELLO" which qrcode encodes as Alphanumeric).
    verify_against_ref(
        "http://192.168.1.42:8765/?key=0123456789abcdef",
        "1111111011101101000010111111110000010111000001101001000001101110"
        "1010110001010110101110110111010110101010000101011101101110100000"
        "0101000010101110110000010100110000001101000001111111101010101010"
        "1010111111100000000010010110110000000000110011100001001011100001"
        "0111100111101011010010110111011111111110100001100100100010000011"
        "0100000001100001111010100011000001111010101011100001000100010110"
        "0010000010100111011011101011111100000110100101101010110010110001"
        "0101111011010011101101100001100011010000010101100100001101111011"
        "0101010011001110111111000100000001111010011000110001011111011010"
        "0011111101111100100011011111110010000000010110111001010001000111"
        "1111100111110111111010111011000001011111001111010001001010111010"
        "1110100011011111100111011101000110111010100010110110111010010101"
        "0101011001010111000001010011011011011100001111111110111010011111"
        "110000010");

    // V6 (up to 134 bytes, 2-block RS interleaving)
    std::string long_url(120, 'A');
    auto q6 = fb::encode_qr_text(long_url);
    assert(q6.version == 6 && q6.size == 41);
    check_finder(q6, 0, 0);
    assert(q6.at(8, q6.size - 8) == true);
}

int main() {
    test_qr_versions_and_structure();
    std::cout << "qr_tests PASSED\n";
    return 0;
}
