/* Constant folding of pure arithmetic. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned k = (3u * 5u) + (8u / 2u); /* 17 */
        acc += i + k;
    }
    runtime.printf("opt_constfold %u\n", acc);
    return 0;
}
