/* mem2reg: scalar locals promoted out of stack slots. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i;
    unsigned a = 1, b = 2, c = 0;
    for (i = 0; i < N; i++) {
        unsigned t = a + b;
        a = b;
        b = t;
        c ^= t;
    }
    runtime.printf("opt_mem2reg %u %u %u\n", a, b, c);
    return 0;
}
