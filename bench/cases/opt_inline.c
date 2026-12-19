/* Inlining of a tiny static helper. */
package main;
import runtime;

enum { N = 30000000 };

static unsigned mix(unsigned x) {
    return x * 3u + 7u;
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        acc += mix(i) ^ mix(i + 1u);
    runtime.printf("opt_inline %u\n", acc);
    return 0;
}
