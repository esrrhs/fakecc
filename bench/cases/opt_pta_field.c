/* PTA field-sensitive heap: stores to distinct offsets of one malloc
 * must not kill each other (gcc -ftree-pta MemKey.off). */
package main;
import runtime;

enum { N = 4000000 };

extern void *malloc(unsigned long n);
extern void free(void *p);

struct Pair { unsigned a; unsigned b; };

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        struct Pair *p = (struct Pair *)malloc(sizeof(struct Pair));
        p->b = x + i;
        p->a = x * 3u + i;
        acc += p->b; /* must still see x+i after store to a */
        acc += p->a;
        free(p);
        x += acc >> 7;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_pta_field %u\n", work(9u));
    return 0;
}
