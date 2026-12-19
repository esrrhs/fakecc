/* PTA: distinct malloc sites never alias (gcc -ftree-pta).
 * Stores through p must not kill loads through q; the second load
 * of *q forwards across the store to *p. */
package main;
import runtime;

enum { N = 5000000 };

extern void *malloc(unsigned long n);
extern void free(void *p);

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned *p = (unsigned *)malloc(16);
        unsigned *q = (unsigned *)malloc(16);
        *q = x + i;
        *p = x * 3u + i;
        acc += *q; /* must still see x+i, not clobbered by *p */
        acc += *p;
        free(p);
        free(q);
        x += acc >> 7;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_pta %u\n", work(9u));
    return 0;
}
