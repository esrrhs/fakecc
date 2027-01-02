/* LodePNG FakeCC port functional tests.
 * Covers CRC32 vector, zlib/DEFLATE compress+decompress round-trip, and
 * lossless PNG encode+decode for RGBA32, RGB24, Grayscale-8, and Palette-8. */
package main;

import lodepng;
import runtime;

typedef unsigned long size_t;
extern void free(void *ptr);

static int failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        runtime.printf("FAIL: %s\n", msg);
        failures++;
    }
}

static void test_crc32(void) {
    const unsigned char *s = (const unsigned char *)"123456789";
    unsigned c = lodepng.lodepng_crc32(s, 9);
    check(c == 0xCBF43926u, "CRC32(123456789) == 0xCBF43926");
}

static void test_zlib_roundtrip(void) {
    unsigned char raw[4096];
    int i;
    for (i = 0; i < 4096; i++) {
        raw[i] = (unsigned char)(((i * 37) ^ (i >> 3)) & 0x3f);
    }
    lodepng.LodePNGCompressSettings cs;
    lodepng.LodePNGDecompressSettings ds;
    lodepng.lodepng_compress_settings_init(&cs);
    lodepng.lodepng_decompress_settings_init(&ds);

    unsigned char *comp = 0;
    size_t comp_size = 0;
    unsigned err = lodepng.lodepng_zlib_compress(&comp, &comp_size, raw, 4096, &cs);
    check(err == 0 && comp != 0 && comp_size > 0 && comp_size < 4096, "zlib compress");

    unsigned char *decomp = 0;
    size_t decomp_size = 0;
    err = lodepng.lodepng_zlib_decompress(&decomp, &decomp_size, comp, comp_size, &ds);
    check(err == 0 && decomp != 0 && decomp_size == 4096, "zlib decompress");
    if (decomp && decomp_size == 4096) {
        check(runtime.memcmp(raw, decomp, 4096) == 0, "zlib roundtrip byte-identical");
    }
    free(comp);
    free(decomp);
}

static void test_rgba32_roundtrip(void) {
    unsigned w = 64, h = 64;
    unsigned char img[64 * 64 * 4];
    unsigned x, y;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            size_t idx = (size_t)(y * w + x) * 4;
            img[idx + 0] = (unsigned char)(x * 4);
            img[idx + 1] = (unsigned char)(y * 4);
            img[idx + 2] = (unsigned char)(((x ^ y) & 8) ? 240 : 30);
            img[idx + 3] = (unsigned char)(128 + ((x + y) & 127));
        }
    }
    unsigned char *png = 0;
    size_t png_size = 0;
    unsigned err = lodepng.lodepng_encode32(&png, &png_size, img, w, h);
    check(err == 0 && png != 0 && png_size > 8, "encode32");

    unsigned char *dec = 0;
    unsigned dw = 0, dh = 0;
    err = lodepng.lodepng_decode32(&dec, &dw, &dh, png, png_size);
    check(err == 0 && dec != 0 && dw == w && dh == h, "decode32");
    if (dec && dw == w && dh == h) {
        check(runtime.memcmp(img, dec, (size_t)w * h * 4) == 0, "RGBA32 roundtrip byte-identical");
    }
    free(png);
    free(dec);
}

static void test_rgb24_and_grey_roundtrip(void) {
    unsigned w = 48, h = 32;
    unsigned char rgb[48 * 32 * 3];
    unsigned char grey[48 * 32];
    unsigned i;
    for (i = 0; i < w * h; i++) {
        rgb[i * 3 + 0] = (unsigned char)((i * 7) & 255);
        rgb[i * 3 + 1] = (unsigned char)((i * 13) & 255);
        rgb[i * 3 + 2] = (unsigned char)((i * 29) & 255);
        grey[i] = (unsigned char)(((i / w) * 5 + (i % w) * 3) & 255);
    }

    unsigned char *png = 0;
    size_t png_size = 0;
    unsigned err = lodepng.lodepng_encode24(&png, &png_size, rgb, w, h);
    check(err == 0 && png != 0, "encode24");
    unsigned char *dec = 0;
    unsigned dw = 0, dh = 0;
    err = lodepng.lodepng_decode24(&dec, &dw, &dh, png, png_size);
    check(err == 0 && dec != 0 && dw == w && dh == h && runtime.memcmp(rgb, dec, (size_t)w * h * 3) == 0,
          "RGB24 roundtrip byte-identical");
    free(png);
    free(dec);

    png = 0; png_size = 0; dec = 0; dw = 0; dh = 0;
    err = lodepng.lodepng_encode_memory(&png, &png_size, grey, w, h, lodepng.LCT_GREY, 8);
    check(err == 0 && png != 0, "encode grey8");
    err = lodepng.lodepng_decode_memory(&dec, &dw, &dh, png, png_size, lodepng.LCT_GREY, 8);
    check(err == 0 && dec != 0 && dw == w && dh == h && runtime.memcmp(grey, dec, (size_t)w * h) == 0,
          "Grey8 roundtrip byte-identical");
    free(png);
    free(dec);
}

static void test_palette_roundtrip(void) {
    unsigned w = 32, h = 32;
    unsigned char idx_img[32 * 32];
    unsigned i;
    for (i = 0; i < w * h; i++) {
        idx_img[i] = (unsigned char)(((i / w) + (i % w)) & 15);
    }

    lodepng.LodePNGState state;
    lodepng.lodepng_state_init(&state);
    state.info_raw.colortype = lodepng.LCT_PALETTE;
    state.info_raw.bitdepth = 8;
    state.info_png.color.colortype = lodepng.LCT_PALETTE;
    state.info_png.color.bitdepth = 8;
    state.encoder.auto_convert = 0;
    for (i = 0; i < 16; i++) {
        lodepng.lodepng_palette_add(&state.info_raw, (unsigned char)(i * 16), (unsigned char)(255 - i * 16), (unsigned char)(i * 11), 255);
        lodepng.lodepng_palette_add(&state.info_png.color, (unsigned char)(i * 16), (unsigned char)(255 - i * 16), (unsigned char)(i * 11), 255);
    }

    unsigned char *png = 0;
    size_t png_size = 0;
    unsigned err = lodepng.lodepng_encode(&png, &png_size, idx_img, w, h, &state);
    check(err == 0 && png != 0, "encode palette8");

    lodepng.LodePNGState dstate;
    lodepng.lodepng_state_init(&dstate);
    dstate.info_raw.colortype = lodepng.LCT_PALETTE;
    dstate.info_raw.bitdepth = 8;
    dstate.decoder.color_convert = 0;
    unsigned char *dec = 0;
    unsigned dw = 0, dh = 0;
    err = lodepng.lodepng_decode(&dec, &dw, &dh, &dstate, png, png_size);
    check(err == 0 && dec != 0 && dw == w && dh == h, "decode palette8");
    if (dec && dw == w && dh == h) {
        check(runtime.memcmp(idx_img, dec, (size_t)w * h) == 0, "Palette8 roundtrip byte-identical");
    }
    lodepng.lodepng_state_cleanup(&state);
    lodepng.lodepng_state_cleanup(&dstate);
    free(png);
    free(dec);
}

int main(void) {
    test_crc32();
    test_zlib_roundtrip();
    test_rgba32_roundtrip();
    test_rgb24_and_grey_roundtrip();
    test_palette_roundtrip();
    if (failures == 0) {
        runtime.printf("lodepng: all tests passed\n");
        return 0;
    }
    runtime.printf("lodepng: %d failure(s)\n", failures);
    return 1;
}
