/* Allocation DCE: unused alloca removed (no address uses). */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned dead_local; /* never used — allocation DCE */
        (void)dead_local;
        acc += i * 3u + 1u;
    }
    runtime.printf("opt_allocation_dce %u\n", acc);
    return 0;
}
