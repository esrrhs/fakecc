/* Benchmark workload for monocypher: AEAD, BLAKE2b, X25519, Ed25519, Argon2i. */
package main;

import monocypher;
import runtime;

typedef unsigned char uint8_t;
typedef unsigned int uint32_t;

enum { MSG_SIZE = 32768 };
static uint8_t pt[MSG_SIZE];
static uint8_t ct[MSG_SIZE];
static uint8_t work_area[64 * 1024];

int main(void) {
    uint8_t key[32], nonce[24], ad[16], mac[16], hash[64];
    uint8_t sk[32], pk[32], sh[32];
    uint8_t ed_seed[32], ed_sk[64], ed_pk[32], ed_sig[64];
    int i, it;

    for (i = 0; i < 32; i++) {
        key[i] = (uint8_t)(i * 7 + 1);
        sk[i] = (uint8_t)(i * 11 + 3);
        ed_seed[i] = (uint8_t)(i * 13 + 5);
    }
    for (i = 0; i < 24; i++) nonce[i] = (uint8_t)(0x40 + i);
    for (i = 0; i < 16; i++) ad[i] = (uint8_t)(0x80 + i);
    for (i = 0; i < MSG_SIZE; i++) pt[i] = (uint8_t)((i * 29 + 7) & 255);

    unsigned int acc = 0;

    /* 1. ChaCha20-Poly1305 AEAD: 16 x 32 KB lock + unlock */
    for (it = 0; it < 16; it++) {
        nonce[0] = (uint8_t)it;
        monocypher.crypto_aead_lock(ct, mac, key, nonce, ad, 16, pt, MSG_SIZE);
        if (monocypher.crypto_aead_unlock(pt, mac, key, nonce, ad, 16, ct, MSG_SIZE) != 0) return 1;
        acc = (acc * 131u) ^ mac[0] ^ mac[15];
    }

    /* 2. BLAKE2b-512: 32 x 32 KB */
    for (it = 0; it < 32; it++) {
        pt[0] = (uint8_t)it;
        monocypher.crypto_blake2b(hash, 64, pt, MSG_SIZE);
        acc = (acc * 131u) ^ hash[0] ^ hash[63];
    }

    /* 3. X25519: 24 key exchanges */
    monocypher.crypto_x25519_public_key(pk, sk);
    for (it = 0; it < 24; it++) {
        sk[0] = (uint8_t)(it + 1);
        monocypher.crypto_x25519(sh, sk, pk);
        acc = (acc * 131u) ^ sh[0] ^ sh[31];
    }

    /* 4. Ed25519: 12 sign + verify */
    monocypher.crypto_eddsa_key_pair(ed_sk, ed_pk, ed_seed);
    for (it = 0; it < 12; it++) {
        pt[0] = (uint8_t)it;
        monocypher.crypto_eddsa_sign(ed_sig, ed_sk, pt, 256);
        if (monocypher.crypto_eddsa_check(ed_sig, ed_pk, pt, 256) != 0) return 2;
        acc = (acc * 131u) ^ ed_sig[0] ^ ed_sig[63];
    }

    /* 5. Argon2i: 64 blocks x 3 passes */
    monocypher.crypto_argon2_config cfg;
    cfg.algorithm = 1;
    cfg.nb_blocks = 64;
    cfg.nb_passes = 3;
    cfg.nb_lanes = 1;
    monocypher.crypto_argon2_inputs inp;
    inp.pass = key;
    inp.salt = ad;
    inp.pass_size = 32;
    inp.salt_size = 16;
    monocypher.crypto_argon2(hash, 32, work_area, cfg, inp, monocypher.crypto_argon2_no_extras);
    for (i = 0; i < 32; i++) acc = (acc * 31u) + hash[i];

    runtime.printf("monocypher %u\n", acc);
    return 0;
}
