/* move-loop-stores over a critical exit edge: CBR break and the normal
 * loop-exit share a join that also has a loop-external predecessor, so
 * sinking the invariant store must split the exit edges rather than
 * inserting at the join. */
package main;
import runtime;

enum { N = 4000000 };

unsigned g_crit;

__attribute__((noinline)) unsigned work(unsigned x, unsigned lim, unsigned skip) {
    unsigned i = 0, acc = 0;
    g_crit = 0;
    if (skip)
        goto join;               /* external pred of join */
    do {
        g_crit = x;              /* loop-invariant store */
        acc += i + x;
        if (i == lim)
            break;               /* CBR → join (critical) */
        x += (acc >> 12);
        i++;
    } while (i < (unsigned)N);   /* latch exit → join (critical) */
join:
    return acc + g_crit;
}

int main(void) {
    /* skip=0 so the loop runs; lim mid-range takes the break edge. */
    runtime.printf("opt_move_loop_stores_crit %u\n", work(7u, N / 2u, 0u));
    return 0;
}
