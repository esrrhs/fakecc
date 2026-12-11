/* Dominating FP constant reuse: the same double constant used in the
 * loop header and body loads from .rodata once and stays in a register
 * instead of reloading at every use. */
package main;
import runtime;

enum { N = 300000 };

__attribute__((noinline)) long long work(double x, unsigned seed) {
    double acc = 0.0;
    int i;
    for (i = 0; i < N; i++) {
        acc += 1.0000001 * x + 2.25;
        if (seed & 1u)
            acc += 1.0000001 * acc;
        seed = seed * 1664525u + 1013904223u;
    }
    return (long long)(acc * 1000.0);
}

int main(void) {
    runtime.printf("opt_fp_const_reuse %lld\n", work(3.25, 12345u));
    return 0;
}
