/* Bit tests: (x & 0x8000) as a select condition becomes a single
 * `test $0x8000, %reg` + cmov instead of and + test + cmov. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned x, unsigned k) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        if (x & 0x8000u)
            acc += 3u;
        if ((x & (1u << (k & 31u))) != 0u)
            acc += 5u;
        if ((x & 0xffu) == 0u)
            acc += 7u;
        x = x * 1664525u + 1013904223u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_bit_tests %u\n", work(12345u, 9u));
    return 0;
}
