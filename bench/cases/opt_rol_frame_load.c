/* Sole-use frame LOAD into ROL: remat once (no duplicate reload).
 * Union byte update kills store-to-load forwarding so the rotate must
 * reload w.u; isel remats that load into the ROL acc and fused_skip
 * drops the earlier LOAD emit — gcc -O1 shape: one load before rol. */
package main;
import runtime;

union Word {
    unsigned u;
    unsigned char b[4];
};

enum { N = 8000000 };

int main(void) {
    union Word w;
    unsigned i, acc;

    w.u = 0x89abcdefu;
    acc = 0;
    for (i = 0; i < N; i++) {
        w.b[i & 3u] ^= (unsigned char)(i & 255u);
        w.u = (w.u << 1) | (w.u >> 31);
        acc += w.u;
    }
    runtime.printf("opt_rol_frame_load %u\n", acc);
    return 0;
}
