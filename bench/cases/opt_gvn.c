/* GVN/CSE: duplicate pure expressions share one computation. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i * 3u + 7u;
        unsigned y = i * 3u + 7u; /* CSE with x */
        acc += x ^ y;
        acc += (x + 1u) + (y + 1u);
    }
    runtime.printf("opt_gvn %u\n", acc);
    return 0;
}
