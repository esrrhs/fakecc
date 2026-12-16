/* Loop store motion (gcc -fstore-motion / move-loop-stores):
 * hoist a loop-invariant STORE that dominates the latch to the unique
 * exit.  Addr may be GADDR (+ const field offset) / ALLOCA / ADDR(alloca).
 * Still requires no other mem/call in the loop and a single exit. */
package main;
import runtime;

enum { N = 20000000 };

struct S { unsigned pad; unsigned slot; };
static struct S g_s;

int main(void) {
    unsigned i, acc = 0;
    unsigned inv = 0x12345678u;
    for (i = 0; i < N; i++) {
        g_s.slot = inv; /* invariant store to GADDR+offset */
        acc += i ^ inv;
    }
    runtime.printf("opt_store_motion %u %u\n", acc, g_s.slot);
    return 0;
}
