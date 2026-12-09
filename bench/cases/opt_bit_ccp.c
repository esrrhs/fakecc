/* Bit-level CCP: on (x&K)==0 edge, uses of (x&K) become 0. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i;
        unsigned t = x & 0x80000000u;
        if (t == 0u)
            acc += t + (x & 0xffu); /* bit-CCP: t is 0 here */
        else
            acc += x;
    }
    runtime.printf("opt_bit_ccp %u\n", acc);
    return 0;
}
