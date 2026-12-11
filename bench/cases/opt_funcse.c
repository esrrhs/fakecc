/* Function CSE for pure calls: pure2() writes no memory, so pure2(x)
 * evaluated twice in one iteration folds to one call (acc + 2*t). */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g[256];

__attribute__((noinline)) unsigned pure2(unsigned x) {
    return x * 5u + g[7u];
}

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        acc += pure2(x) + pure2(x);
        x += acc >> 5;
    }
    return acc;
}

int main(void) {
    unsigned i;
    for (i = 0; i < 256; i++)
        g[i] = i + 1u;
    runtime.printf("opt_funcse %u\n", work(7u));
    return 0;
}
