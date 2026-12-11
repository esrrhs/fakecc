/* CFG simplify: constant branches removed. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        if (1) acc += i;
        if (0) acc += 99u;
        acc ^= i << 1;
    }
    runtime.printf("opt_cfg %u\n", acc);
    return 0;
}
