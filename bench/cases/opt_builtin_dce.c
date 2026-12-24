/* Builtin call DCE/CSE: an unused pure bit builtin is dropped entirely,
 * and two identical popcounts of the same value fold to one popcnt. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        __builtin_popcount(x);
        __builtin_clz(x | 1u);
        unsigned p = __builtin_popcount(x);
        unsigned q = __builtin_popcount(x);
        acc += p + q + (x >> 3);
        x = x * 1664525u + 1013904223u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_builtin_dce %u\n", work(12345u));
    return 0;
}
