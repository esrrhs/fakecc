/* shrink-wrap: early return before callee-saved prologue.
 * Asm evidence on gated: `test`/`jcc` before push %rbx; stub returns the
 * early constant (xor eax for 0, mov imm otherwise) then ret — no CS pop.
 * Slow path pushes callee-saved because `a` is live across sink(). */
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
        return 0u;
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
