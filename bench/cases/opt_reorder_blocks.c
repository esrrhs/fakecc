/* Reorder-blocks: when CBR true target is the next label, invert EQ/NE
 * so fallthrough is the other edge.  noinline callees keep calls visible. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline))
static unsigned path_a(unsigned x) { return x + 1u; }

__attribute__((noinline))
static unsigned path_b(unsigned x) { return x * 3u; }

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        if ((i & 1u) == 0u)
            acc += path_a(i);
        else
            acc += path_b(i);
    }
    runtime.printf("opt_reorder_blocks %u\n", acc);
    return 0;
}
