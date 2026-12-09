/* 2x unroll of a small counted loop. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        acc += i ^ (i << 1);
    runtime.printf("opt_unroll %u\n", acc);
    return 0;
}
