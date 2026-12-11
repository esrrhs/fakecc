/* Register copy-prop: redundant COPY chains should coalesce in RA.
 * Partial — RA coalescing covers many cases; no separate post-RA
 * mov-elimination pass yet. Output matches gcc -O1. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned a = i;
        unsigned b = a;
        unsigned c = b;
        acc += c * 3u + 1u;
    }
    runtime.printf("opt_reg_copyprop %u\n", acc);
    return 0;
}
