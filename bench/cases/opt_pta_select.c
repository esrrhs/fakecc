/* PTA: SELECT of two pointers to the same malloc object keeps identity. */
package main;
import runtime;

enum { N = 3000000 };

extern void *malloc(unsigned long n);
extern void free(void *p);

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned *p = (unsigned *)malloc(16);
        unsigned *q = (i & 1u) ? p : p;
        *q = x + i;
        acc += *p;
        free(p);
        x += acc >> 9;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_pta_select %u\n", work(3u));
    return 0;
}
