// expect: 0
/* Regression test: opt_phiopt (both CFG and SELECT forms) must fold
 * (a == b) ? b : a to a (the false arm) and (a != b) ? b : a to b (the true arm)
 * even when GVN CSEs (b == a) with an earlier (a == b). */
package main;
import runtime;

static unsigned pick_eq(unsigned a, unsigned b) {
    if (a == b) return a;
    return b;
}

static unsigned pick_ne(unsigned a, unsigned b) {
    if (a != b) return a;
    return b;
}

int main(void) {
    unsigned i;
    unsigned acc_eq = 0, acc_ne = 0;
    for (i = 0; i < 64; i++) {
        unsigned a = i * 3u + 1u;
        unsigned b = (i & 1u) ? a : (i * 5u + 2u);
        acc_eq += pick_eq(a, b);
        acc_eq ^= pick_eq(b, a);
        acc_ne += pick_ne(a, b);
        acc_ne ^= pick_ne(b, a);
    }
    unsigned exp_eq = 0, exp_ne = 0;
    for (i = 0; i < 64; i++) {
        unsigned a = i * 3u + 1u;
        unsigned b = (i & 1u) ? a : (i * 5u + 2u);
        exp_eq += b;
        exp_eq ^= a;
        exp_ne += a;
        exp_ne ^= b;
    }
    if (acc_eq != exp_eq || acc_ne != exp_ne) {
        runtime.printf("FAIL eq=%u/%u ne=%u/%u\n", acc_eq, exp_eq, acc_ne, exp_ne);
        return 1;
    }
    return 0;
}
