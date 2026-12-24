/* Loop rotation: bottom-tested form, one branch per trip. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i = 0, acc = 0;
    while (i < N) {
        acc += i * 2u + 1u;
        i++;
    }
    runtime.printf("opt_rotate %u\n", acc);
    return 0;
}
