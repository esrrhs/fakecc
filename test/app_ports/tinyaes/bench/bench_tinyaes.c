/* Benchmark workload for tinyaes: AES-128 CBC encrypt + decrypt. */
package main;

import tinyaes;
import runtime;

typedef unsigned char uint8_t;

enum { BUF_SIZE = 65536, ITERS = 6 };
static uint8_t buf[BUF_SIZE];

int main(void) {
    uint8_t key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
        0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c
    };
    uint8_t iv[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
        0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f
    };
    int i, it;
    for (i = 0; i < BUF_SIZE; i++) {
        buf[i] = (uint8_t)((i * 37 + 13) & 255);
    }

    tinyaes.AES_ctx ctx;
    unsigned int acc = 0;
    for (it = 0; it < ITERS; it++) {
        iv[0] = (uint8_t)it;
        tinyaes.AES_init_ctx_iv(&ctx, key, iv);
        tinyaes.AES_CBC_encrypt_buffer(&ctx, buf, BUF_SIZE);
        acc = (acc * 131u) ^ buf[it * 16] ^ buf[BUF_SIZE - 1 - it];
        tinyaes.AES_init_ctx_iv(&ctx, key, iv);
        tinyaes.AES_CBC_decrypt_buffer(&ctx, buf, BUF_SIZE);
    }
    for (i = 0; i < BUF_SIZE; i += 64) {
        acc = (acc * 31u) + buf[i];
    }
    runtime.printf("tinyaes %u\n", acc);
    return 0;
}
