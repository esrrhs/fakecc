/* malloc/free elimination: a non-escaping constant-size buffer becomes
 * a stack slot (then scalarized), no malloc/free calls in the loop. */
package main;
import runtime;

enum { N = 2000000 };

extern void *malloc(unsigned long n);
extern void free(void *p);

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned *p = (unsigned *)malloc(64);
        p[0] = x + i;
        p[1] = p[0] * 3u;
        acc += p[1];
        free(p);
        x += acc >> 5;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_malloc_dce %u\n", work(7u));
    return 0;
}
