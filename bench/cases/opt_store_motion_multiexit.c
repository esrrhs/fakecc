/* move-loop-stores with two single-pred exits (gcc -fmove-loop-stores). */
package main;
import runtime;

enum { N = 10000000 };

static unsigned g_slot;

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned i, acc = 0;
    unsigned inv = 0xA5A5A5A5u ^ x;
    for (i = 0; i < N; i++) {
        g_slot = inv;
        if ((i & 1u) == 0u)
            acc += i ^ inv;
        else
            acc += (i * 3u) ^ inv;
    }
    return acc + g_slot;
}

int main(void) {
    runtime.printf("opt_store_motion_multiexit %u\n", work(7u));
    return 0;
}
