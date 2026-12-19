/* Dominator opts: edge conditions propagate into dominated blocks;
 * redundant nested compares fold (gcc -ftree-dominator-opts). */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned v = x & 255u;
        if (v == 42u) {
            /* On this edge v==42; nested tests are redundant and the
             * multiply should see the constant. */
            if (v == 42u)
                acc += v * 5u + 3u;
            else
                acc += 1u;
            if (v != 42u)
                acc += 99u;
        } else {
            acc += v;
        }
        x = acc * 3u + 1u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_dom_opts %u\n", work(7u));
    return 0;
}
