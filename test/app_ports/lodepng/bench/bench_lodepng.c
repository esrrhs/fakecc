/* Benchmark workload for lodepng: PNG encode32 + decode32 on 128x128 RGBA. */
package main;

import lodepng;
import runtime;

typedef unsigned long size_t;
extern void free(void *ptr);

enum { W = 128, H = 128, ITERS = 4 };
static unsigned char img[W * H * 4];

int main(void) {
    unsigned x, y;
    unsigned int rng = 0x9e3779b9u;
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            size_t idx = (size_t)(y * W + x) * 4;
            rng = rng * 1664525u + 1013904223u;
            img[idx + 0] = (unsigned char)((x * 2 + (y >> 1)) & 255);
            img[idx + 1] = (unsigned char)((y * 2 + ((x ^ y) & 31)) & 255);
            img[idx + 2] = (unsigned char)(((x * y) >> 4) ^ ((rng >> 24) & 15));
            img[idx + 3] = (unsigned char)(200 + ((x + y) & 55));
        }
    }

    unsigned int acc = 0;
    int it;
    for (it = 0; it < ITERS; it++) {
        img[it * 4] = (unsigned char)(it * 37);
        unsigned char *png = 0;
        size_t png_size = 0;
        if (lodepng.lodepng_encode32(&png, &png_size, img, W, H) != 0) return 1;
        unsigned char *dec = 0;
        unsigned dw = 0, dh = 0;
        if (lodepng.lodepng_decode32(&dec, &dw, &dh, png, png_size) != 0) return 2;
        if (dw != W || dh != H) return 3;
        acc = (acc * 131u) ^ (unsigned int)png_size ^ lodepng.lodepng_crc32(dec, (size_t)W * H * 4);
        free(png);
        free(dec);
    }
    runtime.printf("lodepng %u\n", acc);
    return 0;
}
