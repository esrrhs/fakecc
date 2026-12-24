/* IPA modref + FRE: pure() writes no memory, so the second load of
 * g[x & 255] after the call forwards the first instead of reloading. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g[256];

__attribute__((noinline)) unsigned pure(unsigned x) {
    return x * 3u + 1u;
}

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned a = g[x & 255u];
        unsigned t = pure(x);
        unsigned b = g[x & 255u];
        if (t & 1u)
            acc += a + b;
        else
            acc += a;
        x += t >> 4;
    }
    return acc;
}

int main(void) {
    unsigned i;
    for (i = 0; i < 256; i++)
        g[i] = i * 7u + 1u;
    runtime.printf("opt_ipa_modref %u\n", work(12345u));
    return 0;
}
