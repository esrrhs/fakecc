/* shrink-wrap: early return before callee-saved prologue.
 * Early path returns a nonzero constant so a stub that always xor-eax
 * would miscompile.  Asm: test/jcc before push; stub mov $7,%eax; ret. */
package main;
import runtime;

static unsigned g;

__attribute__((noinline))
static unsigned sink(unsigned x) {
    return x ^ 0x9e3779b9u;
}

__attribute__((noinline))
static unsigned gated(unsigned x) {
    if (x == 0u)
        return 7u;
    unsigned a = x;
    unsigned i;
    for (i = 0; i < 32; i++)
        a = a * 1664525u + 1013904223u;
    /* `a` live across call → callee-saved; early path should skip that push. */
    return a + sink(a);
}

int main(void) {
    unsigned acc = 0;
    unsigned i;
    for (i = 0; i < 20000000; i++) {
        if ((i & 0xfffu) == 0u)
            acc += gated(i);
        else
            acc += gated(0u);
    }
    g = acc;
    runtime.printf("opt_shrink_wrap %u\n", acc);
    return 0;
}
