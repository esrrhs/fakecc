/* Compare-elim: (a-b)==0 becomes a==b.
 * Asm evidence: cmp %reg,%reg and call sink — no sub+test of the difference. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline))
static unsigned sink(unsigned x) {
    return x * 3u + 1u;
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned a = i * 3u + 1u;
        unsigned b = i * 3u + (i & 1u);
        unsigned t = a - b;
        if (t == 0u)
            acc += sink(a);
        else
            acc += sink(b);
    }
    runtime.printf("opt_compare_elim %u\n", acc);
    return 0;
}
