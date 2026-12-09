/* Forward prop (gcc -ftree-forwprop): fold (x+c1)+c2 and (y-c3)+c4.
 * Volatile sinks force the folded immediates to materialize; asm should
 * show lea 0x8 / lea 0x7 (or equivalent) rather than the unfolder chain. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i;
        unsigned y = (x + 3u) + 5u;   /* -> x + 8 */
        unsigned z = (y - 2u) + 1u;   /* -> y - 1 == x + 7 */
        volatile unsigned vy = y;
        volatile unsigned vz = z;
        acc += vy ^ (vz + vy);
    }
    runtime.printf("opt_forwprop %u\n", acc);
    return 0;
}
