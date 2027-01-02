// expect: 0
// Regression test for src/scev.c scev_cprop Phase A (single-predecessor exit_dst):
// When an escaping loop IV is redefined inside a block dominated by exit_dst
// (e.g. an unrolled loop's epilogue loop reusing the same IV phi on its
// backedge, or a follow-up loop reusing the same variable), scev_cprop must
// not replace uses in blocks reachable from that redefinition with the loop's
// exit constant; it must preserve the redefinition and emit the exit copy.
package main;

static unsigned char buf[1024];

static unsigned long long sum_with_epilogue(void) {
    unsigned i;
    unsigned long long sum = 0;
    for (i = 0; i < 1024; i++)
        buf[i] = (unsigned char)((i * 3u + 1u) & 0xffu);
    /* Constant-bound loop with non-multiple-of-8 trip count (1022 = 8*127 + 6)
     * whose body if-converts to IR_SELECT and unrolls with an epilogue loop
     * reusing i. */
    for (i = 2; i < 1024; i++) {
        if ((buf[i] & 1u) != 0)
            sum += i;
    }
    return sum;
}

static unsigned long long reuse_iv_in_second_loop(unsigned limit) {
    unsigned i;
    unsigned long long acc = 0;
    for (i = 0; i < 64; i++) {
        acc += (unsigned long long)(buf[i] & 7u);
    }
    /* Second loop immediately after a constant-trip loop, reusing i. */
    for (; i < limit; i++) {
        acc += (unsigned long long)i;
    }
    return acc;
}

int main(void) {
    unsigned long long s1 = sum_with_epilogue();
    /* buf[i] = (3*i + 1) & 0xff is odd iff i is even.
     * Sum of even i in [2, 1023] = 2 + 4 + ... + 1022 = 2 * (511 * 512 / 2) = 261632. */
    if (s1 != 261632ULL) return 1;

    unsigned long long s2 = reuse_iv_in_second_loop(70);
    unsigned long long expect2 = 0;
    for (unsigned k = 0; k < 64; k++) expect2 += (unsigned long long)(((k * 3u + 1u) & 0xffu) & 7u);
    for (unsigned k = 64; k < 70; k++) expect2 += (unsigned long long)k;
    if (s2 != expect2) return 2;

    return 0;
}
