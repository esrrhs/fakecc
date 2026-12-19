/* Code sinking: pure op used only on rare side should sink. */
package main;
import runtime;

enum { N = 25000000 };

static unsigned sink_helper(unsigned x, unsigned rare) {
    unsigned t = x * 17u + 9u; /* sinkable into rare path */
    if (rare)
        return t ^ 0x55u;
    return x;
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned rare = ((i & 1023u) == 0u);
        acc += sink_helper(i, rare);
    }
    runtime.printf("opt_sink %u\n", acc);
    return 0;
}
