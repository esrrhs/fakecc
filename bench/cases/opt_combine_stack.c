/* combine-stack-adjustments: adjacent add/sub $imm,%rsp coalesce.
 * caller() passes 9 GP args → 3 stack slots (odd) + alignment pad.
 * Without combining: sub $8 (pad) then pushes.  With combining: one sub
 * covering pad+first slot (or merged holes) — not back-to-back sub $8.
 * Leaf work() also omits useless even-CS +8 (omit-fp empty integer leaf). */
package main;
import runtime;

enum { N = 2000000 };

__attribute__((noinline))
static unsigned sink9(unsigned a, unsigned b, unsigned c, unsigned d,
                      unsigned e, unsigned f, unsigned g, unsigned h,
                      unsigned i) {
    return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h ^ i;
}

__attribute__((noinline))
static unsigned caller(unsigned x) {
    return sink9(x, x + 1u, x + 2u, x + 3u,
                 x + 4u, x + 5u, x + 6u, x + 7u, x + 8u);
}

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
        acc += caller(i) + work(i);
    runtime.printf("opt_combine_stack %u\n", acc);
    return 0;
}
