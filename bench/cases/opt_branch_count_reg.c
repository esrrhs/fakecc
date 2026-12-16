/* Branch-count-reg / ivcanon NE latch (gcc -fbranch-count-reg):
 * counted loop with entry guard becomes NE against the bound. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned work(unsigned n) {
    unsigned i, acc = 0;
    if (n > 0u) {
        for (i = 0u; i < n; i++)
            acc += i * 3u + 1u;
    }
    return acc;
}

int main(void) {
    runtime.printf("opt_branch_count_reg %u\n", work((unsigned)N));
    return 0;
}
