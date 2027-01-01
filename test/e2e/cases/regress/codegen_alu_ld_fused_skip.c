// expect: 0
// Regression test for src/codegen.c alu_ld_at vs fused_skip conflict.
// When a load feeds an ALU op whose other operand is itself fused/skipped,
// codegen must not fold the load into the ALU op referencing the skipped value.
package main;

unsigned int mix_loads(const unsigned int *a, const unsigned int *b,
                       const unsigned int *c, int n) {
    unsigned int s0 = 0x12345678u, s1 = 0x9abcdef0u;
    unsigned int s2 = 0x0fedcba9u, s3 = 0x87654321u;
    for (int i = 0; i < n; i++) {
        unsigned int x = a[i];
        unsigned int y = b[i];
        unsigned int z = c[i];
        unsigned int t1 = (x + y) ^ (z - y);
        unsigned int t2 = (b[i] + a[i]) + (c[i] ^ a[i]);
        unsigned int t3 = (a[i] - c[i]) ^ (b[i] + z);
        s0 += t1 + (a[i] ^ b[i]);
        s1 ^= t2 - (c[i] + x);
        s2 += t3 ^ (b[i] - a[i]);
        s3 ^= (s0 + s1) ^ (s2 + z);
    }
    return s0 ^ s1 ^ s2 ^ s3;
}

int main(void) {
    unsigned int a[8], b[8], c[8];
    for (int i = 0; i < 8; i++) {
        a[i] = (unsigned int)(i * 17 + 3);
        b[i] = (unsigned int)(i * 31 + 11);
        c[i] = (unsigned int)(i * 53 + 7);
    }
    /* Compute reference with volatile barrier to prevent load/ALU fusion. */
    unsigned int ref0 = 0x12345678u, ref1 = 0x9abcdef0u;
    unsigned int ref2 = 0x0fedcba9u, ref3 = 0x87654321u;
    for (int i = 0; i < 8; i++) {
        volatile unsigned int vx = a[i];
        volatile unsigned int vy = b[i];
        volatile unsigned int vz = c[i];
        unsigned int x = vx, y = vy, z = vz;
        unsigned int t1 = (x + y) ^ (z - y);
        unsigned int t2 = (y + x) + (z ^ x);
        unsigned int t3 = (x - z) ^ (y + z);
        ref0 += t1 + (x ^ y);
        ref1 ^= t2 - (z + x);
        ref2 += t3 ^ (y - x);
        ref3 ^= (ref0 + ref1) ^ (ref2 + z);
    }
    unsigned int got = mix_loads(a, b, c, 8);
    unsigned int exp = ref0 ^ ref1 ^ ref2 ^ ref3;
    return (got == exp) ? 0 : 1;
}
