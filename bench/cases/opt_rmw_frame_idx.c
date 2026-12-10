/* Indexed frame byte RMW: w.b[i&3] += / ^=  →  addb/xorb %reg, disp(%rbp,%idx,1)
 * like gcc -O1 (pun / union lane updates).  Constant-offset mem_rmw and
 * indexed abs32 already covered; this hits stack base + variable index. */
package main;
import runtime;

union Word {
    unsigned u;
    unsigned char b[4];
};

enum { N = 5000000 };

int main(void) {
    union Word w;
    unsigned i, acc;

    w.u = 0x10203040u;
    acc = 0;
    for (i = 0; i < N; i++) {
        w.b[i & 3u] = (unsigned char)(w.b[i & 3u] + (unsigned char)(i & 15u));
        w.b[(i + 2u) & 3u] ^= (unsigned char)(i & 255u);
        acc += w.u;
    }
    runtime.printf("opt_rmw_frame_idx %u\n", acc);
    return 0;
}
