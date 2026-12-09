/* IV canon: prefer IV on the left of ADD (c + iv -> iv + c). */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned y = 5u + i; /* canon -> i + 5 */
        acc += y;
    }
    runtime.printf("opt_ivcanon %u\n", acc);
    return 0;
}
