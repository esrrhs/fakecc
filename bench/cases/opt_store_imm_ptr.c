/* Imm store through a GP-held pointer: movb/movl $imm, (%reg).
 * Exercises store_imm on pointer IVs (not frame/rip/abs32). */
package main;
import runtime;

enum { N = 4000000 };
static unsigned char bytes[N];
static unsigned words[N / 4];

int main(void) {
    unsigned i, acc = 0;
    unsigned char *bp = bytes;
    unsigned char *bend = bytes + N;
    unsigned *wp = words;
    unsigned *wend = words + N / 4;

    while (bp != bend) {
        *bp = 0xa5;
        bp = bp + 1;
    }
    while (wp != wend) {
        *wp = 0x11u;
        wp = wp + 1;
    }
    for (i = 0; i < N; i++)
        acc += bytes[i];
    for (i = 0; i < N / 4; i++)
        acc ^= words[i] * (i + 1u);
    runtime.printf("opt_store_imm_ptr %u\n", acc);
    return 0;
}
