// Portable unit tests for fb_pair_crypto.hpp (FIPS 180-4 SHA-256 + RFC 7748 X25519 + pairing SAS/AE).
#include "fb_pair_crypto.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

static void test_sha256_vectors() {
    uint8_t dig[32];
    char hex[65];

    fbpair::sha256("", 0, dig);
    fbpair::to_hex(dig, 32, hex);
    assert(std::strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    fbpair::sha256("abc", 3, dig);
    fbpair::to_hex(dig, 32, hex);
    assert(std::strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    const char *msg = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    fbpair::sha256(msg, std::strlen(msg), dig);
    fbpair::to_hex(dig, 32, hex);
    assert(std::strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);
}

static void test_x25519_rfc7748() {
    // RFC 7748 Section 6.1 official Diffie-Hellman test vector
    uint8_t alice_priv[32], alice_pub_exp[32], bob_priv[32], bob_pub_exp[32], shared_exp[32];
    assert(fbpair::from_hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", 64, alice_priv, 32));
    assert(fbpair::from_hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", 64, alice_pub_exp, 32));
    assert(fbpair::from_hex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", 64, bob_priv, 32));
    assert(fbpair::from_hex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", 64, bob_pub_exp, 32));
    assert(fbpair::from_hex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", 64, shared_exp, 32));

    uint8_t alice_pub[32], bob_pub[32], sh1[32], sh2[32];
    fbpair::x25519_public(alice_pub, alice_priv);
    fbpair::x25519_public(bob_pub, bob_priv);
    assert(std::memcmp(alice_pub, alice_pub_exp, 32) == 0);
    assert(std::memcmp(bob_pub, bob_pub_exp, 32) == 0);

    fbpair::x25519(sh1, alice_priv, bob_pub);
    fbpair::x25519(sh2, bob_priv, alice_pub);
    assert(std::memcmp(sh1, shared_exp, 32) == 0);
    assert(std::memcmp(sh2, shared_exp, 32) == 0);
    assert(!fbpair::is_all_zero32(sh1));

    // Zero low-order point produces all-zero shared secret (must be rejected by caller)
    uint8_t zero[32]{};
    uint8_t bad[32]{};
    fbpair::x25519(bad, alice_priv, zero);
    assert(fbpair::is_all_zero32(bad));
}

static void test_pairing_roundtrip_and_tamper() {
    uint8_t s3_priv[32], cpz_priv[32], s3_pub[32], cpz_pub[32], sh_s3[32], sh_cpz[32];
    for (int i = 0; i < 32; ++i) {
        s3_priv[i] = static_cast<uint8_t>(0x11 + i * 3);
        cpz_priv[i] = static_cast<uint8_t>(0xA5 + i * 5);
    }
    fbpair::x25519_public(s3_pub, s3_priv);
    fbpair::x25519_public(cpz_pub, cpz_priv);
    fbpair::x25519(sh_s3, s3_priv, cpz_pub);
    fbpair::x25519(sh_cpz, cpz_priv, s3_pub);
    assert(std::memcmp(sh_s3, sh_cpz, 32) == 0);

    // Both sides derive identical 4-digit SAS confirmation code
    const uint32_t code1 = fbpair::sas_code(sh_s3, s3_pub, cpz_pub);
    const uint32_t code2 = fbpair::sas_code(sh_cpz, s3_pub, cpz_pub);
    assert(code1 == code2 && code1 < 10000u);

    // Encrypt & decrypt realistic FilmBox direct AP pair (49 bytes)
    const char *payload = "FilmBox-c060953b 0123456789abcdef0123456789abcdef";
    const size_t plen = std::strlen(payload);
    uint8_t nonce[16];
    for (int i = 0; i < 16; ++i) nonce[i] = static_cast<uint8_t>(0x42 + i);

    uint8_t ct[64]{}, mac[32]{}, pt[64]{};
    fbpair::encrypt_payload(sh_cpz, nonce, reinterpret_cast<const uint8_t *>(payload), plen, ct, mac);
    assert(std::memcmp(ct, payload, plen) != 0);
    assert(fbpair::decrypt_payload(sh_s3, nonce, ct, plen, mac, pt));
    assert(std::memcmp(pt, payload, plen) == 0);

    // Tampered ciphertext or MAC must be rejected
    ct[5] ^= 0x01;
    assert(!fbpair::decrypt_payload(sh_s3, nonce, ct, plen, mac, pt));
    ct[5] ^= 0x01;
    mac[10] ^= 0x80;
    assert(!fbpair::decrypt_payload(sh_s3, nonce, ct, plen, mac, pt));
}

int main() {
    test_sha256_vectors();
    test_x25519_rfc7748();
    test_pairing_roundtrip_and_tamper();
    std::puts("pair_tests PASSED");
    return 0;
}
