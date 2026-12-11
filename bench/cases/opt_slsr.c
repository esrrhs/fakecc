/* Straight-line strength reduction: same-base multiples in one additive
 * tree collapse to a single multiply (4x + (4x+8) + (12x+16) + 3x + 9x
 * becomes 32x + 24, one shl + lea in the loop body). */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned a = x * 4u;
        unsigned b = x * 4u + 8u;
        unsigned c = x * 12u + 16u;
        unsigned d = x * 3u;
        unsigned e = d + x * 6u;
        acc += a + b + c + d + e;
        x += acc >> 5;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_slsr %u\n", work(12345u));
    return 0;
}
