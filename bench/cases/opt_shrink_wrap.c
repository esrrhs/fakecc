/* shrink-wrap: not implemented yet.  Bench requires noinline heavy so the
 * call remains; once shrink-wrap exists, the fast path should avoid heavy's
 * frame setup.  Output matches gcc -O1. */
package main;
import runtime;

static unsigned g;

__attribute__((noinline))
static unsigned heavy(unsigned x) {
    unsigned i, a = x;
    for (i = 0; i < 64; i++)
        a = a * 1664525u + 1013904223u;
    return a;
}

int main(void) {
    unsigned acc = 0;
    unsigned i;
    for (i = 0; i < 20000000; i++) {
        if ((i & 0xfffu) == 0u)
            acc += heavy(i);
        else
            acc += i;
    }
    g = acc;
    runtime.printf("opt_shrink_wrap %u\n", acc);
    return 0;
}
