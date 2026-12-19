/* Dead store elimination on overwritten locals. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned slot;
        slot = i * 3u;      /* dead store */
        slot = i * 5u + 1u; /* kills previous */
        acc += slot;
    }
    runtime.printf("opt_dse %u\n", acc);
    return 0;
}
