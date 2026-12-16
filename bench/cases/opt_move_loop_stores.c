/* move-loop-stores: invariant store sunk past loop with two exits. */
package main;
import runtime;

enum { N = 3000000 };

unsigned g_sink;

__attribute__((noinline)) unsigned work(unsigned x, unsigned lim) {
    unsigned i, acc = 0;
    g_sink = 0;
    for (i = 0; i < N; i++) {
        g_sink = x;          /* loop-invariant store */
        acc += i + x;
        if (i == lim)
            break;
        x += (acc >> 11);
    }
    return acc + g_sink;
}

int main(void) {
    runtime.printf("opt_move_loop_stores %u\n", work(9u, N - 1u));
    return 0;
}
