/* Strength reduction: mul by power-of-two -> shift. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        acc += i * 8u;
        acc ^= i * 4u;
        acc += (i * 16u) >> 2;
    }
    runtime.printf("opt_strength %u\n", acc);
    return 0;
}
