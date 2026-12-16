/* TER equality: on (a==b) edge, substitute and fold a later a==b to 1. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned mix(unsigned a, unsigned b) {
    unsigned r = 0;
    if (a == b) {
        r += a + b;          /* TER: b -> a */
        if (a == b)          /* TER: fold to true */
            r += 1u;
        r ^= a * 3u;
    } else {
        r += a ^ b;
    }
    return r;
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned a = i & 255u;
        unsigned b = (i * 3u) & 255u;
        acc += mix(a, b);
        acc += mix(a, a);
    }
    runtime.printf("opt_ter %u\n", acc);
    return 0;
}
