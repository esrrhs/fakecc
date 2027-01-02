/* Monocypher 4.x FakeCC port functional tests.
 * Covers BLAKE2b (RFC 7693 vectors + streaming), X25519 (RFC 7748 vector + DH),
 * Ed25519 (sign/verify/tamper), ChaCha20-Poly1305 AEAD, and Argon2i. */
package main;

import monocypher;
import runtime;

typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef unsigned long size_t;

static int failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        runtime.printf("FAIL: %s\n", msg);
        failures++;
    }
}

static void test_blake2b(void) {
    /* RFC 7693 / BLAKE2b-512("") */
    static const uint8_t want_empty[64] = {
        0x78,0x6a,0x02,0xf7,0x42,0x01,0x59,0x03,0xc6,0xc6,0xfd,0x85,0x25,0x52,0xd2,0x72,
        0x91,0x2f,0x47,0x40,0xe1,0x58,0x47,0x61,0x8a,0x86,0xe2,0x17,0xf7,0x1f,0x54,0x19,
        0xd2,0x5e,0x10,0x31,0xaf,0xee,0x58,0x53,0x13,0x89,0x64,0x44,0x93,0x4e,0xb0,0x4b,
        0x90,0x3a,0x68,0x5b,0x14,0x48,0xb7,0x55,0xd5,0x6f,0x70,0x1a,0xfe,0x9b,0xe2,0xce
    };
    /* BLAKE2b-512("abc") */
    static const uint8_t want_abc[64] = {
        0xba,0x80,0xa5,0x3f,0x98,0x1c,0x4d,0x0d,0x6a,0x27,0x97,0xb6,0x9f,0x12,0xf6,0xe9,
        0x4c,0x21,0x2f,0x14,0x68,0x5a,0xc4,0xb7,0x4b,0x12,0xbb,0x6f,0xdb,0xff,0xa2,0xd1,
        0x7d,0x87,0xc5,0x39,0x2a,0xab,0x79,0x2d,0xc2,0x52,0xd5,0xde,0x45,0x33,0xcc,0x95,
        0x18,0xd3,0x8a,0xa8,0xdb,0xf1,0x92,0x5a,0xb9,0x23,0x86,0xed,0xd4,0x00,0x99,0x23
    };
    uint8_t got[64];
    uint8_t abc[3];
    abc[0] = 'a'; abc[1] = 'b'; abc[2] = 'c';

    monocypher.crypto_blake2b(got, 64, abc, 0);
    check(monocypher.crypto_verify64(got, want_empty) == 0, "BLAKE2b-512 empty vector");

    monocypher.crypto_blake2b(got, 64, abc, 3);
    check(monocypher.crypto_verify64(got, want_abc) == 0, "BLAKE2b-512 abc vector");

    /* Streaming matches one-shot */
    monocypher.crypto_blake2b_ctx ctx;
    monocypher.crypto_blake2b_init(&ctx, 64);
    monocypher.crypto_blake2b_update(&ctx, abc, 1);
    monocypher.crypto_blake2b_update(&ctx, abc + 1, 2);
    monocypher.crypto_blake2b_final(&ctx, got);
    check(monocypher.crypto_verify64(got, want_abc) == 0, "BLAKE2b-512 streaming matches one-shot");
}

static void test_x25519(void) {
    /* RFC 7748 Section 5.2 test vector 1 */
    static const uint8_t scalar[32] = {
        0xa5,0x46,0xe3,0x6b,0xf0,0x52,0x7c,0x9d,0x3b,0x16,0x15,0x4b,0x82,0x46,0x5e,0xdd,
        0x62,0x14,0x4c,0x0a,0xc1,0xfc,0x5a,0x18,0x50,0x6a,0x22,0x44,0xba,0x44,0x9a,0xc4
    };
    static const uint8_t u_coord[32] = {
        0xe6,0xdb,0x68,0x67,0x58,0x30,0x30,0xdb,0x35,0x94,0xc1,0xa4,0x24,0xb1,0x5f,0x7c,
        0x72,0x66,0x24,0xec,0x26,0xb3,0x35,0x3b,0x10,0xa9,0x03,0xa6,0xd0,0xab,0x1c,0x4c
    };
    static const uint8_t want[32] = {
        0xc3,0xda,0x55,0x37,0x9d,0xe9,0xc6,0x90,0x8e,0x94,0xea,0x4d,0xf2,0x8d,0x08,0x4f,
        0x32,0xec,0xcf,0x03,0x49,0x1c,0x71,0xf7,0x54,0xb4,0x07,0x55,0x77,0xa2,0x85,0x52
    };
    uint8_t out[32];
    monocypher.crypto_x25519(out, scalar, u_coord);
    check(monocypher.crypto_verify32(out, want) == 0, "X25519 RFC 7748 vector");

    /* Alice-Bob DH round-trip */
    uint8_t sk_a[32], pk_a[32], sk_b[32], pk_b[32], sh_a[32], sh_b[32];
    int i;
    for (i = 0; i < 32; i++) {
        sk_a[i] = (uint8_t)(0x11 + i * 3);
        sk_b[i] = (uint8_t)(0x77 + i * 5);
    }
    monocypher.crypto_x25519_public_key(pk_a, sk_a);
    monocypher.crypto_x25519_public_key(pk_b, sk_b);
    monocypher.crypto_x25519(sh_a, sk_a, pk_b);
    monocypher.crypto_x25519(sh_b, sk_b, pk_a);
    check(monocypher.crypto_verify32(sh_a, sh_b) == 0, "X25519 Alice/Bob shared secret");
}

static void test_ed25519(void) {
    uint8_t seed[32], sk[64], pk[32], sig[64];
    uint8_t msg[48];
    int i;
    for (i = 0; i < 32; i++) seed[i] = (uint8_t)(0xa0 + i);
    for (i = 0; i < 48; i++) msg[i] = (uint8_t)(i * 7 + 3);

    monocypher.crypto_eddsa_key_pair(sk, pk, seed);
    monocypher.crypto_eddsa_sign(sig, sk, msg, 48);
    check(monocypher.crypto_eddsa_check(sig, pk, msg, 48) == 0, "Ed25519 valid signature");

    msg[17] ^= 1;
    check(monocypher.crypto_eddsa_check(sig, pk, msg, 48) != 0, "Ed25519 rejects tampered message");
    msg[17] ^= 1;
    sig[5] ^= 0x80;
    check(monocypher.crypto_eddsa_check(sig, pk, msg, 48) != 0, "Ed25519 rejects tampered signature");
}

static void test_aead(void) {
    uint8_t key[32], nonce[24], ad[16], pt[128], ct[128], dec[128], mac[16];
    int i;
    for (i = 0; i < 32; i++) key[i] = (uint8_t)(i + 1);
    for (i = 0; i < 24; i++) nonce[i] = (uint8_t)(0x40 + i);
    for (i = 0; i < 16; i++) ad[i] = (uint8_t)(0x80 + i);
    for (i = 0; i < 128; i++) pt[i] = (uint8_t)(i * 13 + 5);

    monocypher.crypto_aead_lock(ct, mac, key, nonce, ad, 16, pt, 128);
    check(runtime.memcmp(ct, pt, 128) != 0, "AEAD ciphertext differs from plaintext");
    check(monocypher.crypto_aead_unlock(dec, mac, key, nonce, ad, 16, ct, 128) == 0, "AEAD unlock succeeds");
    check(runtime.memcmp(dec, pt, 128) == 0, "AEAD decrypted matches plaintext");

    mac[0] ^= 1;
    check(monocypher.crypto_aead_unlock(dec, mac, key, nonce, ad, 16, ct, 128) != 0, "AEAD rejects tampered MAC");
    mac[0] ^= 1;
    ct[63] ^= 1;
    check(monocypher.crypto_aead_unlock(dec, mac, key, nonce, ad, 16, ct, 128) != 0, "AEAD rejects tampered ciphertext");
}

static void test_argon2(void) {
    static uint8_t work_area[32 * 1024];
    uint8_t hash1[32], hash2[32], hash3[32];
    uint8_t pass[8];
    uint8_t salt[16];
    int i;
    for (i = 0; i < 8; i++) pass[i] = (uint8_t)('a' + i);
    for (i = 0; i < 16; i++) salt[i] = (uint8_t)(0x30 + i);

    monocypher.crypto_argon2_config cfg;
    cfg.algorithm = 1; /* CRYPTO_ARGON2_I */
    cfg.nb_blocks = 32;
    cfg.nb_passes = 2;
    cfg.nb_lanes = 1;

    monocypher.crypto_argon2_inputs inp;
    inp.pass = pass;
    inp.salt = salt;
    inp.pass_size = 8;
    inp.salt_size = 16;

    monocypher.crypto_argon2(hash1, 32, work_area, cfg, inp, monocypher.crypto_argon2_no_extras);
    monocypher.crypto_argon2(hash2, 32, work_area, cfg, inp, monocypher.crypto_argon2_no_extras);
    check(monocypher.crypto_verify32(hash1, hash2) == 0, "Argon2i deterministic");

    pass[0] ^= 1;
    monocypher.crypto_argon2(hash3, 32, work_area, cfg, inp, monocypher.crypto_argon2_no_extras);
    check(monocypher.crypto_verify32(hash1, hash3) != 0, "Argon2i distinct password -> distinct hash");
}

int main(void) {
    test_blake2b();
    test_x25519();
    test_ed25519();
    test_aead();
    test_argon2();
    if (failures == 0) {
        runtime.printf("monocypher: all tests passed\n");
        return 0;
    }
    runtime.printf("monocypher: %d failure(s)\n", failures);
    return 1;
}
