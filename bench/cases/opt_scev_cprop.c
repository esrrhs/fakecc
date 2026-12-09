/* SCEV copy-prop: exit use of IV becomes N.
 * Asm evidence: xor $0x1312d00 (N=20000000), not xor of the IV register. */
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
