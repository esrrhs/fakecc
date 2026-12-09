/* Induction-variable strength reduction on array strides. */
package main;
import runtime;

enum { N = 4000000 };
static unsigned buf[N];

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        buf[i] = i * 3u + 1u;
    for (i = 0; i < N; i++)
        acc += buf[i] ^ (i * 12u);
    runtime.printf("opt_ivsr %u\n", acc);
    return 0;
}
