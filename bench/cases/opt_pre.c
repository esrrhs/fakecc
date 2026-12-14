/* Partial redundancy elimination: both arms of the branch load g[idx]
 * first, so one load hoists above the branch and the arms just use it. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g[256];

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned a;
    if (x & 1u)
        a = g[x & 255u];
    else
        a = g[x & 255u];
    return a + (x >> 3);
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < 256; i++)
        g[i] = i + 1u;
    for (i = 0; i < N; i++)
        acc += work(i ^ (acc >> 5));
    runtime.printf("opt_pre %u\n", acc);
    return 0;
}
