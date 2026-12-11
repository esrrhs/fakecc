/* LICM: hoist loop-invariant arithmetic. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    unsigned k = 12345u;
    for (i = 0; i < N; i++) {
        unsigned inv = k * 17u + 9u; /* invariant */
        acc += i + inv;
    }
    runtime.printf("opt_licm %u\n", acc);
    return 0;
}
