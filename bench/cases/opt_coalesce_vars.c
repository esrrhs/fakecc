/* Coalesce-vars: copy-related SSA values share a register
 * (gcc -ftree-coalesce-vars).  Fibonacci-style phi + copy chain. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, a = 1u, b = 1u, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = a + b;
        a = b;
        b = t;
        acc ^= t;
    }
    runtime.printf("opt_coalesce_vars %u\n", acc);
    return 0;
}
