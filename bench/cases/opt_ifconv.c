/* If-conversion: simple triangle to cmov/select. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0, a = 1, b = 2;
    for (i = 0; i < N; i++) {
        unsigned bit = i & 1u;
        unsigned t = bit ? a + (i & 7u) : b ^ (i & 15u);
        acc += t;
        a = t;
        b = a + 1u;
    }
    runtime.printf("opt_ifconv %u\n", acc);
    return 0;
}
