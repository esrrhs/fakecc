/* DCE: dead computations must not affect the timed path. */
package main;
import runtime;

enum { N = 25000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned dead = i * i * 19u + 3u; /* unused */
        (void)dead;
        acc += i * 3u + 1u;
    }
    runtime.printf("opt_dce %u\n", acc);
    return 0;
}
