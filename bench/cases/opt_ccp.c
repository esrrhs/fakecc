/* Conditional constant propagation: uses of x on (x==K) edge become K. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i & 255u;
        if (x == 17u)
            acc += x * 3u + 1u; /* CCP should see x as 17 here */
        else
            acc += x;
        acc ^= (x << 1);
    }
    runtime.printf("opt_ccp %u\n", acc);
    return 0;
}
