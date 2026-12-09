/* PHI opt: if (a==b) r=a; else r=b; collapses. */
package main;
import runtime;

enum { N = 25000000 };

static unsigned pick(unsigned a, unsigned b) {
    unsigned r;
    if (a == b)
        r = a;
    else
        r = b;
    return r;
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned a = i * 3u;
        unsigned b = (i & 1u) ? a : (i * 5u);
        acc += pick(a, b);
        acc ^= pick(b, a);
    }
    runtime.printf("opt_phiopt %u\n", acc);
    return 0;
}
