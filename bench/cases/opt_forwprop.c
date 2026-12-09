/* Forward prop: fold (x+c1)+c2 chains in a hot loop. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i;
        unsigned y = (x + 3u) + 5u;   /* -> x + 8 */
        unsigned z = (y - 2u) + 1u;   /* -> x + 7 */
        acc += z;
        acc ^= y;
    }
    runtime.printf("opt_forwprop %u\n", acc);
    return 0;
}
