// expect: 0
// Regression test for opt_coalesce_byte_xor fallback self-re-coalescing bug.
// When dst and src pointers may alias (unknown at compile time),
// opt_coalesce_byte_xor emits a runtime overlap check branching to a fast
// IR_VBXOR block and a scalar fallback block.  Previously, the pass matched
// its own scalar fallback block 32 times in a row, bloating code size and
// exhausting the round budget.
package main;

static void xor16(unsigned char *dst, const unsigned char *src) {
    for (int i = 0; i < 16; i++) {
        dst[i] ^= src[i];
    }
}

int main(void) {
    unsigned char buf[32];
    for (int i = 0; i < 32; i++) buf[i] = (unsigned char)(i * 7 + 3);

    /* Non-overlapping XOR: buf[0..15] ^= buf[16..31] */
    unsigned char exp1[16];
    for (int i = 0; i < 16; i++) exp1[i] = (unsigned char)(buf[i] ^ buf[i + 16]);
    xor16(buf, buf + 16);
    for (int i = 0; i < 16; i++) {
        if (buf[i] != exp1[i]) return 1;
    }

    /* Overlapping forward XOR (scalar fallback path): buf[1..16] ^= buf[0..15] */
    unsigned char ref[32];
    for (int i = 0; i < 32; i++) ref[i] = buf[i];
    for (int i = 0; i < 16; i++) ref[i + 1] ^= ref[i];
    xor16(buf + 1, buf);
    for (int i = 0; i < 32; i++) {
        if (buf[i] != ref[i]) return 2;
    }

    return 0;
}
