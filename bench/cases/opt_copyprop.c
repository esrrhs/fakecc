/* Copy propagation through temps. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = i;
        unsigned u = t;
        unsigned v = u;
        acc += v * 2u + 1u;
    }
    runtime.printf("opt_copyprop %u\n", acc);
    return 0;
}
