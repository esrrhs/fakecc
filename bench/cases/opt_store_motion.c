/* Loop-invariant store should move out of the loop. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g_slot;

int main(void) {
    unsigned i, acc = 0;
    unsigned inv = 0x12345678u;
    for (i = 0; i < N; i++) {
        g_slot = inv; /* invariant store */
        acc += i ^ inv;
    }
    runtime.printf("opt_store_motion %u %u\n", acc, g_slot);
    return 0;
}
