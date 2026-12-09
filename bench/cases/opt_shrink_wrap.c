/* shrink-wrap (gcc -fshrink-wrap): delay prologue past early exits.
 * Not yet implemented in fakecc codegen — bench keeps output parity with
 * gcc -O1 and documents the intended future transform. */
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
