/* Loop header copy shape: the latch re-tests the header condition, so
 * the compare fuses into the latch branch (cmp + jae) instead of
 * materializing a setcc boolean and testing it. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g[256];

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    i = 0;
    while (i < N) {
        acc += g[x & 255u] + i;
        x += acc >> 3;
        i++;
        if (i < N)
            acc += g[x & 255u];
    }
    return acc;
}

int main(void) {
    unsigned i;
    for (i = 0; i < 256; i++)
        g[i] = i + 1u;
    runtime.printf("opt_tree_ch %u\n", work(7u));
    return 0;
}
