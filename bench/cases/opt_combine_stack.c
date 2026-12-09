/* Leaf rsp cleanup (not full combine-stack-adjustments): omit-fp empty
 * integer leaves skip the useless even-CS +8 bump.  Asm evidence on work:
 * no sub/add %rsp — only lea/xor/ret (matches gcc -O1 for this shape).
 * Merging adjacent real stack adjustments remains TODO. */
package main;
import runtime;

enum { N = 5000000 };

__attribute__((noinline))
static unsigned work(unsigned x) {
    unsigned tmp[4];
    tmp[0] = x;
    tmp[1] = x + 1u;
    tmp[2] = x + 2u;
    tmp[3] = x + 3u;
    return tmp[0] ^ tmp[1] ^ tmp[2] ^ tmp[3];
}

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        acc += work(i);
    runtime.printf("opt_combine_stack %u\n", acc);
    return 0;
}
