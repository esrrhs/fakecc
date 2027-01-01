// expect: 0
package main;

/* Regression test for opt_forward_agg_call_ret out-of-bounds udef[] read
 * in mem_decompose_ptr: committing earlier 16-byte aggregate-returning calls
 * incremented fn->next_value_id and rewrote their loads to IR_COPY of the
 * newly allocated SSA values while subsequent candidates still queried the
 * original-nv-sized udef[]/is_const[]/cval[] tables. */

typedef struct {
    long a;
    long b;
} Pair;

__attribute__((noinline))
static Pair make_pair(long x, long y) {
    Pair p;
    p.a = x;
    p.b = y;
    return p;
}

__attribute__((noinline))
static long sink(long a, long b, long c, long d) {
    return (a ^ b) + (c ^ d);
}

__attribute__((noinline))
static long run_many(long seed) {
    long acc = seed;
    /* Large constants populate cval[] / adjacent heap chunks so an OOB
     * udef[cur] read reliably dereferences an invalid instruction index. */
    long k1 = 0x55555555L;
    long k2 = 0x66666666L;
    long k3 = 0x77777777L;

    Pair p0 = make_pair(acc + 1, k1);
    long a0 = p0.a, b0 = p0.b;
    Pair p1 = make_pair(a0 + 2, k2);
    acc += sink(a0, b0, k1, k2);
    long a1 = p1.a, b1 = p1.b;
    Pair p2 = make_pair(a1 + 3, k3);
    acc += sink(a1, b1, a0, b0);
    long a2 = p2.a, b2 = p2.b;
    Pair p3 = make_pair(a2 + 4, k1);
    acc += sink(a2, b2, a1, b1);
    long a3 = p3.a, b3 = p3.b;
    Pair p4 = make_pair(a3 + 5, k2);
    acc += sink(a3, b3, a2, b2);
    long a4 = p4.a, b4 = p4.b;
    Pair p5 = make_pair(a4 + 6, k3);
    acc += sink(a4, b4, a3, b3);
    long a5 = p5.a, b5 = p5.b;
    Pair p6 = make_pair(a5 + 7, k1);
    acc += sink(a5, b5, a4, b4);
    long a6 = p6.a, b6 = p6.b;
    Pair p7 = make_pair(a6 + 8, k2);
    acc += sink(a6, b6, a5, b5);
    long a7 = p7.a, b7 = p7.b;
    Pair p8 = make_pair(a7 + 9, k3);
    acc += sink(a7, b7, a6, b6);
    long a8 = p8.a, b8 = p8.b;
    Pair p9 = make_pair(a8 + 10, k1);
    acc += sink(a8, b8, a7, b7);
    long a9 = p9.a, b9 = p9.b;
    Pair p10 = make_pair(a9 + 11, k2);
    acc += sink(a9, b9, a8, b8);
    long a10 = p10.a, b10 = p10.b;
    Pair p11 = make_pair(a10 + 12, k3);
    acc += sink(a10, b10, a9, b9);
    long a11 = p11.a, b11 = p11.b;
    Pair p12 = make_pair(a11 + 13, k1);
    acc += sink(a11, b11, a10, b10);
    long a12 = p12.a, b12 = p12.b;
    Pair p13 = make_pair(a12 + 14, k2);
    acc += sink(a12, b12, a11, b11);
    long a13 = p13.a, b13 = p13.b;
    Pair p14 = make_pair(a13 + 15, k3);
    acc += sink(a13, b13, a12, b12);
    long a14 = p14.a, b14 = p14.b;
    Pair p15 = make_pair(a14 + 16, k1);
    acc += sink(a14, b14, a13, b13);
    long a15 = p15.a, b15 = p15.b;
    acc += sink(a15, b15, a14, b14);
    return acc;
}

int main(void) {
    long r = run_many(42);
    long exp = 42;
    long ks[3] = { 0x55555555L, 0x66666666L, 0x77777777L };
    long as[16], bs[16];
    as[0] = exp + 1; bs[0] = ks[0];
    for (int i = 1; i < 16; i++) {
        as[i] = as[i - 1] + (i + 1);
        bs[i] = ks[i % 3];
        if (i == 1)
            exp += (as[0] ^ bs[0]) + (ks[0] ^ ks[1]);
        else
            exp += (as[i - 1] ^ bs[i - 1]) + (as[i - 2] ^ bs[i - 2]);
    }
    exp += (as[15] ^ bs[15]) + (as[14] ^ bs[14]);
    return (r == exp) ? 0 : 1;
}
