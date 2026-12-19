/* FRE: dominating identical DIV with nonzero const divisor is CSE'd. */
package main;
import runtime;

enum { N = 5000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 1; i < N; i++) {
        unsigned q1 = i / 7u;
        unsigned q2 = i / 7u; /* FRE -> copy of q1 */
        acc += q1 + q2;
    }
    runtime.printf("opt_fre %u\n", acc);
    return 0;
}
