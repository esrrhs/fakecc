/* Auto-inc/dec: merge p=p+c1; p=p+c2 into p=p+(c1+c2). */
package main;
import runtime;

enum { N = 5000000 };
static unsigned buf[8];

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned *p = buf;
        p = p + 1;
        p = p + 2; /* auto-inc merge -> p = buf + 3 */
        *p = i;
        acc += buf[3] ^ i;
    }
    runtime.printf("opt_auto_inc_dec %u\n", acc);
    return 0;
}
