/* Expression TER into EQ/NE: sole-use (x+K) folded into compare
 * (gcc -ftree-ter).  work() compares (x+3) so the add can sink into the
 * compare constant. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned t = x + 3u;
        if (t == (i & 255u))
            acc += t;
        else
            acc += x ^ i;
        x = acc * 3u + 1u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_ter_cmp %u\n", work(9u));
    return 0;
}
