/* -fdefer-pop: delay post-call add %rsp across straight-line ALU until the
 * next call / CFG edge.  add8 pushes 2 stack args; work() does ALU on the
 * return before the next call so an immediate cleanup would pay an extra
 * add/sub pair per iteration. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline))
static unsigned add8(unsigned a, unsigned b, unsigned c, unsigned d,
                     unsigned e, unsigned f, unsigned g, unsigned h) {
    return a + b + c + d + e + f + g + h;
}

__attribute__((noinline))
static unsigned work(unsigned x) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = add8(x, x + 1u, x + 2u, x + 3u,
                          x + 4u, x + 5u, x + 6u, x + 7u);
        acc += t + (t * 2u) + (i & 255u);
        x = acc * 3u + 1u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_defer_pop %u\n", work(9u));
    return 0;
}
