#pragma once
// Zero-dependency portable X25519 (RFC 7748) + SHA-256 (FIPS 180-4) pairing crypto.
// Shared identically between FilmBox Native (Cardputer Zero) and StickS3 Viewfinder (ESP32-S3).
// Provides ECDH key agreement, 4-digit SAS visual confirmation, and authenticated payload encryption.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace fbpair {

// -------- SHA-256 (FIPS 180-4) --------
class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void reset() noexcept {
        h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u; h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
        h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu; h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
        total_ = 0;
        buf_len_ = 0;
    }

    void update(const void *data, size_t len) noexcept {
        const auto *p = static_cast<const uint8_t *>(data);
        total_ += len;
        while (len > 0) {
            const size_t take = (64u - buf_len_ < len) ? (64u - buf_len_) : len;
            std::memcpy(buf_ + buf_len_, p, take);
            buf_len_ += take;
            p += take;
            len -= take;
            if (buf_len_ == 64u) {
                compress(buf_);
                buf_len_ = 0;
            }
        }
    }

    void update(const char *cstr) noexcept {
        if (cstr) update(cstr, std::strlen(cstr));
    }

    void final(uint8_t out[32]) noexcept {
        const uint64_t bit_len = total_ * 8ull;
        buf_[buf_len_++] = 0x80u;
        if (buf_len_ > 56u) {
            std::memset(buf_ + buf_len_, 0, 64u - buf_len_);
            compress(buf_);
            buf_len_ = 0;
        }
        std::memset(buf_ + buf_len_, 0, 56u - buf_len_);
        for (int i = 0; i < 8; ++i) {
            buf_[56 + i] = static_cast<uint8_t>((bit_len >> (56 - i * 8)) & 0xFFu);
        }
        compress(buf_);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((h_[i] >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<uint8_t>(h_[i] & 0xFFu);
        }
        reset();
    }

private:
    static inline uint32_t rotr(uint32_t x, unsigned n) noexcept {
        return (x >> n) | (x << (32u - n));
    }

    void compress(const uint8_t block[64]) noexcept {
        static constexpr uint32_t k[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i * 4 + 0]) << 24) |
                   (uint32_t(block[i * 4 + 1]) << 16) |
                   (uint32_t(block[i * 4 + 2]) << 8) |
                   uint32_t(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    uint32_t h_[8]{};
    uint64_t total_ = 0;
    uint8_t buf_[64]{};
    size_t buf_len_ = 0;
};

inline void sha256(const void *data, size_t len, uint8_t out[32]) noexcept {
    Sha256 s;
    s.update(data, len);
    s.final(out);
}

// -------- X25519 / Curve25519 (RFC 7748, constant-time TweetNaCl-style gf[16]) --------
namespace x25519_detail {

using gf = int64_t[16];

inline void car25519(gf o) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        const int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

inline void sel25519(gf p, gf q, int b) noexcept {
    const int64_t c = ~(static_cast<int64_t>(b) - 1);
    for (int i = 0; i < 16; ++i) {
        const int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

inline void pack25519(uint8_t o[32], const gf n) noexcept {
    gf m, t;
    for (int i = 0; i < 16; ++i) t[i] = n[i];
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const int b = static_cast<int>((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = static_cast<uint8_t>(t[i] & 0xff);
        o[2 * i + 1] = static_cast<uint8_t>((t[i] >> 8) & 0xff);
    }
}

inline void unpack25519(gf o, const uint8_t n[32]) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] = static_cast<int64_t>(n[2 * i]) + (static_cast<int64_t>(n[2 * i + 1]) << 8);
    }
    o[15] &= 0x7fff;
}

inline void A(gf o, const gf a, const gf b) noexcept {
    for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
}

inline void Z(gf o, const gf a, const gf b) noexcept {
    for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
}

inline void M(gf o, const gf a, const gf b) noexcept {
    int64_t t[31]{};
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    }
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car25519(o);
    car25519(o);
}

inline void S(gf o, const gf a) noexcept { M(o, a, a); }

inline void inv25519(gf o, const gf i) noexcept {
    gf c;
    for (int a = 0; a < 16; ++a) c[a] = i[a];
    for (int a = 253; a >= 0; --a) {
        S(c, c);
        if (a != 2 && a != 4) M(c, c, i);
    }
    for (int a = 0; a < 16; ++a) o[a] = c[a];
}

}  // namespace x25519_detail

inline void x25519(uint8_t q[32], const uint8_t n[32], const uint8_t p[32]) noexcept {
    using namespace x25519_detail;
    static constexpr gf k121665 = {0xdb41, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t z[32];
    std::memcpy(z, n, 32);
    z[31] = static_cast<uint8_t>((z[31] & 127) | 64);
    z[0] &= 248;

    gf x{}, a{}, b{}, c{}, d{}, e{}, f{};
    unpack25519(x, p);
    for (int i = 0; i < 16; ++i) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;

    for (int i = 254; i >= 0; --i) {
        const int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        A(e, a, c);
        Z(a, a, c);
        A(c, b, d);
        Z(b, b, d);
        S(d, e);
        S(f, a);
        M(a, c, a);
        M(c, b, e);
        A(e, a, c);
        Z(a, a, c);
        S(b, a);
        Z(c, d, f);
        M(a, c, k121665);
        A(a, a, d);
        M(c, c, a);
        M(a, d, f);
        M(d, b, x);
        S(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    inv25519(c, c);
    M(a, a, c);
    pack25519(q, a);
}

inline void x25519_public(uint8_t pub[32], const uint8_t priv[32]) noexcept {
    static constexpr uint8_t kBase[32] = {9};
    x25519(pub, priv, kBase);
}

inline bool is_all_zero32(const uint8_t v[32]) noexcept {
    uint8_t acc = 0;
    for (int i = 0; i < 32; ++i) acc |= v[i];
    return acc == 0;
}

// -------- Pairing SAS + Authenticated Stream Cipher --------
// Computes a 4-digit visual confirmation code (0000..9999) bound to both public keys + shared secret.
inline uint32_t sas_code(const uint8_t shared[32],
                         const uint8_t pub_s3[32],
                         const uint8_t pub_cpz[32]) noexcept {
    uint8_t h[32];
    Sha256 s;
    s.update("FB-PAIR-SAS-v1");
    s.update(shared, 32);
    s.update(pub_s3, 32);
    s.update(pub_cpz, 32);
    s.final(h);
    const uint32_t v = (uint32_t(h[0]) << 24) | (uint32_t(h[1]) << 16) |
                       (uint32_t(h[2]) << 8) | uint32_t(h[3]);
    return v % 10000u;
}

inline void encrypt_payload(const uint8_t shared[32],
                            const uint8_t nonce[16],
                            const uint8_t *pt,
                            size_t len,
                            uint8_t *ct,
                            uint8_t mac[32]) noexcept {
    size_t off = 0;
    uint8_t blk = 0;
    while (off < len) {
        uint8_t ks[32];
        Sha256 s;
        s.update("FB-PAIR-ENC-v1");
        s.update(shared, 32);
        s.update(nonce, 16);
        s.update(&blk, 1);
        s.final(ks);
        const size_t take = (len - off < 32u) ? (len - off) : 32u;
        for (size_t i = 0; i < take; ++i) {
            ct[off + i] = static_cast<uint8_t>(pt[off + i] ^ ks[i]);
        }
        off += take;
        ++blk;
    }
    Sha256 m;
    m.update("FB-PAIR-MAC-v1");
    m.update(shared, 32);
    m.update(nonce, 16);
    m.update(ct, len);
    m.final(mac);
}

inline bool decrypt_payload(const uint8_t shared[32],
                            const uint8_t nonce[16],
                            const uint8_t *ct,
                            size_t len,
                            const uint8_t mac[32],
                            uint8_t *pt) noexcept {
    uint8_t expect[32];
    Sha256 m;
    m.update("FB-PAIR-MAC-v1");
    m.update(shared, 32);
    m.update(nonce, 16);
    m.update(ct, len);
    m.final(expect);
    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) diff |= static_cast<uint8_t>(expect[i] ^ mac[i]);
    if (diff != 0) return false;

    size_t off = 0;
    uint8_t blk = 0;
    while (off < len) {
        uint8_t ks[32];
        Sha256 s;
        s.update("FB-PAIR-ENC-v1");
        s.update(shared, 32);
        s.update(nonce, 16);
        s.update(&blk, 1);
        s.final(ks);
        const size_t take = (len - off < 32u) ? (len - off) : 32u;
        for (size_t i = 0; i < take; ++i) {
            pt[off + i] = static_cast<uint8_t>(ct[off + i] ^ ks[i]);
        }
        off += take;
        ++blk;
    }
    return true;
}

// -------- Hex helpers --------
inline void to_hex(const uint8_t *src, size_t len, char *out) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2 + 0] = kHex[(src[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[src[i] & 0xFu];
    }
    out[len * 2] = '\0';
}

inline bool from_hex(const char *hex, size_t hex_len, uint8_t *out, size_t out_len) noexcept {
    if (!hex || hex_len != out_len * 2u) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < out_len; ++i) {
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

// Shared constants for FilmBox <-> StickS3 Scheme A wireless pairing AP.
inline constexpr char kPairApPrefix[] = "FilmBox-PAIR-";
inline constexpr char kPairApPsk[] = "FilmBox-Pair-Bootstrap";
inline constexpr char kPairCameraIp[] = "10.77.54.1";
inline constexpr char kPairClientIp[] = "10.77.54.2";
inline constexpr uint8_t kDirectChannel = 6;

}  // namespace fbpair
