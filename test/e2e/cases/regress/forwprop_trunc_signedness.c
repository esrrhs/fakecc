// expect: 0
// Regression test for src/opt.c opt_forwprop multi-def & signedness guard on
// same-width IR_TRUNC -> IR_COPY and TRUNC(SEXT/ZEXT/COPY) forwarding.
package main;

int signed_vs_unsigned_retag(int neg, int n) {
    unsigned int u = (unsigned int)neg;
    unsigned long long widened = (unsigned long long)u;
    if (widened != 0xffffffffULL) return 1;

    /* Signed comparison vs unsigned comparison on same bit pattern. */
    int s_lt = (neg < 0);
    int u_gt = (u > 100u);
    if (!s_lt || !u_gt) return 2;

    /* Multi-def phi passed through narrowing/widening casts in a loop. */
    unsigned int acc = 0x80000000u;
    for (int i = 0; i < n; i++) {
        int as_signed = (int)acc;
        if (i == 0 && as_signed >= 0) return 3;
        long long ext = (long long)as_signed;
        if (i == 0 && ext >= 0) return 4;
        acc = (unsigned int)((int)acc + 1);
    }
    if (acc != 0x80000004u) return 5;
    return 0;
}

int main(void) {
    return signed_vs_unsigned_retag(-1, 4);
}
