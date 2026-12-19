/* Phiprop: after both preds store the same value to addr, join load -> COPY. */
package main;
import runtime;

enum { N = 10000000 };
static unsigned slot;

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned same = (i * 3u) ^ 0x9eu;
        if (i & 1u)
            slot = same;
        else
            slot = same; /* identical stores in both preds */
        acc += slot + i; /* load should forward `same` */
    }
    runtime.printf("opt_phiprop %u\n", acc);
    return 0;
}
