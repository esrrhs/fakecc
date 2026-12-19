/* Peephole: x|0, x&~0, x^0, x+0 style folds. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i;
        x = x | 0u;
        x = x ^ 0u;
        x = x + 0u;
        x = x & 0xffffffffu;
        acc += x;
    }
    runtime.printf("opt_peephole %u\n", acc);
    return 0;
}
