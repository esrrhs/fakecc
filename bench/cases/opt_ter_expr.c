/* Expression TER: sole-use (x+K) folded into a later add (gcc -ftree-ter). */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = x + 3u;
        acc += t + (i & 255u);
        x = acc * 3u + 1u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_ter_expr %u\n", work(9u));
    return 0;
}
