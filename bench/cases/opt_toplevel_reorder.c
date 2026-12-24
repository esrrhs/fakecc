/* toplevel-reorder: non-static globals before statics; exercise emitters. */
package main;
import runtime;

static unsigned s_cnt;
unsigned g_acc;

__attribute__((noinline)) void bump(unsigned v) {
    s_cnt += v;
    g_acc += s_cnt;
}

int main(void) {
    unsigned i;
    for (i = 0; i < 1000000u; i++)
        bump(i & 255u);
    runtime.printf("opt_toplevel_reorder %u %u\n", g_acc, s_cnt);
    return 0;
}
