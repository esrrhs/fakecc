// expect: 0
// Regression test for src/opt.c opt_loop_unroll2 operand remapping:
// When cloning a single-block loop body containing a 3-operand instruction
// such as IR_SELECT (which reads ci.c as its condition), every unrolled copy
// must remap ci.c through vmap rather than reusing copy 0's condition.
package main;

static unsigned char bits[128];

static unsigned long long count_selected(unsigned n) {
    unsigned i;
    unsigned long long sum = 0;
    for (i = 0; i < n; i++) {
        if ((bits[i >> 3] & (unsigned char)(1u << (i & 7))) == 0)
            continue;
        sum += i;
    }
    return sum;
}

int main(void) {
    /* Set only odd bits (0xAA = 0b10101010): every even i (including copy 0
     * of an 8x-unrolled loop starting at i=0) has bit == 0, while odd i have
     * bit == 1.  If unroll2 fails to remap IR_SELECT's ci.c, all 8 copies
     * test copy 0's bit and return 0. */
    for (unsigned i = 0; i < 128; i++) bits[i] = 0xAAu;

    unsigned long long got = count_selected(1000);
    /* Sum of odd numbers in [0, 999] = 500 * 500 = 250000. */
    if (got != 250000ULL) return 1;

    /* Also test starting from an odd pattern (0x55 = even bits set). */
    for (unsigned i = 0; i < 128; i++) bits[i] = 0x55u;
    unsigned long long got2 = count_selected(1000);
    /* Sum of even numbers in [0, 998] = 2 * (499 * 500 / 2) = 249500. */
    if (got2 != 249500ULL) return 2;

    return 0;
}
