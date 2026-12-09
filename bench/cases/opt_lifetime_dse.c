/* Lifetime DSE: store killed by later store to same addr before any load. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned slot;
        slot = i * 9u;       /* dead */
        slot = i * 11u + 3u; /* kills previous */
        acc += slot;
    }
    runtime.printf("opt_lifetime_dse %u\n", acc);
    return 0;
}
