/* AND into SIB index home + byte operand from a live reg:
 *   - zext(i&3) coalesces onto the AND so isel writes the index home
 *     directly (no mov %and,%idx before addb/xorb).
 *   - byte RMW peels sole-use COPY/ZEXT/TRUNC and x&0xff (movzbl) so the
 *     xor uses %regb of the live value (gcc xor %al, mem). */
package main;
import runtime;

union Word {
    unsigned u;
    unsigned char b[4];
};

enum { N = 4000000 };

int main(void) {
    union Word w;
    unsigned i, acc, t;

    w.u = 0x0a0b0c0du;
    acc = 0;
    t = 0;
    for (i = 0; i < N; i++) {
        w.b[i & 3u] = (unsigned char)(w.b[i & 3u] + (unsigned char)(i & 7u));
        w.b[(i + 1u) & 3u] ^= (unsigned char)(t & 255u);
        t += 11u;
        acc += w.u;
    }
    runtime.printf("opt_and_idx_home %u\n", acc);
    return 0;
}
