/* Reassociation of additive chains with constants. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = i + 1u + 2u + 3u + 4u;
        acc += t;
    }
    runtime.printf("opt_reassoc %u\n", acc);
    return 0;
}
