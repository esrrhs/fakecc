/* IPA reference: never-stored file-scope object stays valid across a
 * non-escaping call (gcc -fipa-reference).  Second load of g_ro after
 * pure() should forward. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned g_ro = 0x9abcdef0u; /* never stored after init */

__attribute__((noinline)) unsigned pure(unsigned x) {
    return x * 3u + 1u;
}

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        unsigned a = g_ro;
        unsigned t = pure(x);
        unsigned b = g_ro;
        acc += a + b + (t & 1u);
        x += t >> 4;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_ipa_reference %u\n", work(12345u));
    return 0;
}
