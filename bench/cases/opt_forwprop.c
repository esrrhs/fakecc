/* Forward prop: fold (x+c1)+c2 with single-use inner.
 * Asm evidence: lea 0x8(x) and lea -0x1(y).  gcc may also strength-reduce
 * the IV to start at 8; that IV bias is separate from forwprop. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i;
        unsigned y = (x + 3u) + 5u;   /* -> x + 8 */
        unsigned z = (y - 2u) + 1u;   /* -> y - 1 */
        volatile unsigned vy = y;
        volatile unsigned vz = z;
        acc += vy ^ (vz + vy);
    }
    runtime.printf("opt_forwprop %u\n", acc);
    return 0;
}
