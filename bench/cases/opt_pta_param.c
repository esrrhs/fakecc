/* PTA: fresh malloc never aliases a pointer parameter (gcc -ftree-pta).
 * Store through p must not kill the load of *q from malloc. */
package main;
import runtime;

enum { N = 4000000 };

extern void *malloc(unsigned long n);
extern void free(void *p);

__attribute__((noinline)) unsigned work(unsigned *p, unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned *q = (unsigned *)malloc(16);
        *q = x + i;
        *p = x * 3u + i;   /* must not clobber *q */
        acc += *q;
        acc += *p;
        free(q);
        x += acc >> 7;
    }
    return acc;
}

int main(void) {
    unsigned slot = 0;
    runtime.printf("opt_pta_param %u\n", work(&slot, 9u));
    return 0;
}
