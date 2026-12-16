/* Guess-branch-probability: EQ against a constant is cold (gcc
 * -fguess-branch-probability); __builtin_expect marks the hot arm. */
package main;
import runtime;

enum { N = 20000000 };

__attribute__((noinline)) unsigned hot(unsigned x) { return x + 1u; }
__attribute__((noinline)) unsigned cold(unsigned x) { return x * 3u; }

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        if (__builtin_expect((i & 255u) == 0u, 0))
            acc += cold(i);
        else
            acc += hot(i);
    }
    runtime.printf("opt_guess_branch_probability %u\n", acc);
    return 0;
}
