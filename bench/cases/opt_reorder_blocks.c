/* Reorder-blocks: invert CBR so fallthrough matches next label.
 * Pass implemented but not yet enabled at -O1 (stage2 fixed-point). */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        if (i & 1u)
            acc += i * 3u;
        else
            acc += i;
        acc ^= i << 1;
    }
    runtime.printf("opt_reorder_blocks %u\n", acc);
    return 0;
}
