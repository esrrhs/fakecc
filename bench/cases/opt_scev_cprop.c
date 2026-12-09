/* SCEV copy-prop: after for(i=0;i<N;i++), exit uses of i become N.
 * Pass implemented but not yet enabled at -O1 (stage2 fixed-point). */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        acc += i;
    acc ^= i;
    runtime.printf("opt_scev_cprop %u\n", acc);
    return 0;
}
