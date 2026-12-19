/* SROA: small aggregate fields promoted to scalars. */
package main;
import runtime;

enum { N = 20000000 };

struct Pair { unsigned a; unsigned b; };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        struct Pair p;
        p.a = i;
        p.b = i * 3u + 1u;
        acc += p.a ^ p.b;
        acc += p.a + p.b;
    }
    runtime.printf("opt_sroa %u\n", acc);
    return 0;
}
