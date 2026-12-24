#include "fakecc/a64.h"
#include "fakecc/reg_arm64.h"
#include "test_framework.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Golden words produced by `clang -arch arm64` from an equivalent
 * reference assembly (see git history of this test for the .s listing).
 * 100 instructions: GP / loads / branches / FP in three label groups
 * laid out exactly like the reference so branch displacements match. */
static const uint32_t GOLDEN[100] = {
    /* ── GP (45) ── */
    0xd2800000, 0xd29fffe1, 0xd2a00022, 0xd2c00043, 0xd2e00064,
    0xf2b579a5, 0x92800006, 0x929fffe7, 0xaa0903e8, 0x2a0b03ea,
    0x91000020, 0x913ffc62, 0x914004a4, 0xd10004e6, 0x1103fc20,
    0x51000462,
    0x8b020020, 0xcb050083, 0xab0800e6, 0xeb0b0149, 0xcb0d03ec,
    0x0b020c20,
    0x8a020020, 0xaa050083, 0xca0800e6,
    0x92401c20, 0x92781c62, 0xb24000a4, 0x12003ce6,
    0xd37ff820, 0xd3410062, 0xd348fca4, 0x9361fce6, 0x531f7928,
    0x531f7d6a, 0x13107dac,
    0x9b027c20, 0x9b059883, 0x9ac90907, 0x9acc0d6a,
    0xf100001f, 0xf13ffc3f, 0xeb03005f, 0x7100049f, 0x6b0600bf,
    /* ── loads (25) ── */
    0xf9000020, 0xf9000420, 0xf903fc20, 0xf9400062, 0xf97ffca4,
    0xb9000420, 0xb940fc62,
    0x39000020, 0x39400462,
    0x790004a4, 0x797ffce6,
    0xb9800528, 0x3980016a, 0x798005ac,
    0xf8626820, 0xf8256883, 0x786868e6, 0x38ab6949,
    0xa9000440, 0xa9010c82, 0xa9bf14c4, 0xa9402127, 0xa9422969,
    0x29408440, 0x29bf8c82,
    /* ── branches (14) ── */
    0x17ffffba, 0x97ffffe6, 0xb4fff700, 0xb5fffc81, 0x34fff6c2,
    0x35fffc43,
    0x54fff680, 0x54fffc01, 0x54fff64d, 0x54fffbc8,
    0xd65f03c0, 0xd4001001, 0x90000000, 0x91000000,
    /* ── FP (16) ── */
    0x1e604020, 0x1e204062,
    0x1e6628a4, 0x1e292907, 0x1e6c096a, 0x1e6f19cd, 0x1e723a30,
    0x1e742260,
    0x9e6202d5, 0x1e220317, 0x9e780359, 0x1e38039b,
    0xfd000c20, 0xfd400862, 0xbd0004a4, 0xbd4000e6,
};

static uint32_t word_at(const A64Asm *a, size_t i) {
    uint32_t w;
    memcpy(&w, a->code.data + i * 4, 4);
    return w;
}

/* Emit the exact instruction stream the golden words were taken from. */
static void emit_reference(A64Asm *a, int *lgp, int *lloads, int *lbranch) {
    *lgp = a64_new_label(a);
    a64_bind(a, *lgp);
    a64_movz(a, A64_X0, 0, 0, 1);
    a64_movz(a, A64_X1, 0xffff, 0, 1);
    a64_movz(a, A64_X2, 1, 1, 1);
    a64_movz(a, A64_X3, 2, 2, 1);
    a64_movz(a, A64_X4, 3, 3, 1);
    a64_movk(a, A64_X5, 0xabcd, 1, 1);
    a64_movn(a, A64_X6, 0, 0, 1);
    a64_movn(a, A64_X7, 0xffff, 0, 1);
    a64_mov_reg(a, A64_X8, A64_X9, 1);
    a64_mov_reg(a, A64_W10, A64_W11, 0);

    a64_add_imm12(a, A64_X0, A64_X1, 0, 0, 1, 0);
    a64_add_imm12(a, A64_X2, A64_X3, 4095, 0, 1, 0);
    a64_add_imm12(a, A64_X4, A64_X5, 1, 1, 1, 0);
    a64_sub_imm12(a, A64_X6, A64_X7, 1, 0, 1, 0);
    a64_add_imm12(a, A64_W0, A64_W1, 255, 0, 0, 0);
    a64_sub_imm12(a, A64_W2, A64_W3, 1, 0, 0, 0);

    a64_add_reg(a, A64_X0, A64_X1, A64_X2, A64_LSL, 0, 1, 0);
    a64_sub_reg(a, A64_X3, A64_X4, A64_X5, A64_LSL, 0, 1, 0);
    a64_add_reg(a, A64_X6, A64_X7, A64_X8, A64_LSL, 0, 1, 1);
    a64_sub_reg(a, A64_X9, A64_X10, A64_X11, A64_LSL, 0, 1, 1);
    a64_neg(a, A64_X12, A64_X13, 1);
    a64_add_reg(a, A64_W0, A64_W1, A64_W2, A64_LSL, 3, 0, 0);

    a64_and_reg(a, A64_X0, A64_X1, A64_X2, 1);
    a64_or_reg(a, A64_X3, A64_X4, A64_X5, 1);
    a64_eor_reg(a, A64_X6, A64_X7, A64_X8, 1);
    T_ASSERT_EQ_INT(a64_and_imm(a, A64_X0, A64_X1, 0xff, 1), 0);
    T_ASSERT_EQ_INT(a64_and_imm(a, A64_X2, A64_X3, 0xff00, 1), 0);
    T_ASSERT_EQ_INT(a64_or_imm(a, A64_X4, A64_X5, 1, 1), 0);
    T_ASSERT_EQ_INT(a64_and_imm(a, A64_W6, A64_W7, 0xffff, 0), 0);

    a64_lsl_imm(a, A64_X0, A64_X1, 1, 1);
    a64_lsl_imm(a, A64_X2, A64_X3, 63, 1);
    a64_lsr_imm(a, A64_X4, A64_X5, 8, 1);
    a64_asr_imm(a, A64_X6, A64_X7, 33, 1);
    a64_lsl_imm(a, A64_W8, A64_W9, 1, 0);
    a64_lsr_imm(a, A64_W10, A64_W11, 31, 0);
    a64_asr_imm(a, A64_W12, A64_W13, 16, 0);

    a64_mul(a, A64_X0, A64_X1, A64_X2, 1);
    a64_msub(a, A64_X3, A64_X4, A64_X5, A64_X6, 1);
    a64_udiv(a, A64_X7, A64_X8, A64_X9, 1);
    a64_sdiv(a, A64_X10, A64_X11, A64_X12, 1);

    a64_cmp_imm12(a, A64_X0, 0, 0, 1);
    a64_cmp_imm12(a, A64_X1, 4095, 0, 1);
    a64_cmp_reg(a, A64_X2, A64_X3, 1);
    a64_cmp_imm12(a, A64_W4, 1, 0, 0);
    a64_cmp_reg(a, A64_W5, A64_W6, 0);

    *lloads = a64_new_label(a);
    a64_bind(a, *lloads);
    a64_str64(a, A64_X0, A64_X1, 0);
    a64_str64(a, A64_X0, A64_X1, 8);
    a64_str64(a, A64_X0, A64_X1, 0x7f8);
    a64_ldr64(a, A64_X2, A64_X3, 0);
    a64_ldr64(a, A64_X4, A64_X5, 0x7ff8);
    a64_str32(a, A64_W0, A64_X1, 4);
    a64_ldr32(a, A64_W2, A64_X3, 0xfc);
    a64_str8(a, A64_W0, A64_X1, 0);
    a64_ldr8(a, A64_W2, A64_X3, 1);
    a64_str16(a, A64_W4, A64_X5, 2);
    a64_ldr16(a, A64_W6, A64_X7, 0x1ffe);
    a64_ldrsw(a, A64_X8, A64_X9, 4);
    a64_ldrsb64(a, A64_X10, A64_X11, 0);
    a64_ldrsh64(a, A64_X12, A64_X13, 2);
    a64_ldr64_reg(a, A64_X0, A64_X1, A64_X2);
    a64_str64_reg(a, A64_X3, A64_X4, A64_X5);
    a64_ldr16_reg(a, A64_W6, A64_X7, A64_X8);
    a64_ldrsb64_reg(a, A64_X9, A64_X10, A64_X11);
    a64_stp64(a, A64_X0, A64_X1, A64_X2, 0, A64_PAIR_OFFSET);
    a64_stp64(a, A64_X2, A64_X3, A64_X4, 16, A64_PAIR_OFFSET);
    a64_stp64(a, A64_X4, A64_X5, A64_X6, -16, A64_PAIR_PRE);
    a64_ldp64(a, A64_X7, A64_X8, A64_X9, 0, A64_PAIR_OFFSET);
    a64_ldp64(a, A64_X9, A64_X10, A64_X11, 32, A64_PAIR_OFFSET);
    a64_ldp32(a, A64_W0, A64_W1, A64_X2, 4, A64_PAIR_OFFSET);
    a64_stp32(a, A64_W2, A64_W3, A64_X4, -4, A64_PAIR_PRE);

    *lbranch = a64_new_label(a);
    a64_bind(a, *lbranch);
    a64_b(a, *lgp);
    a64_bl(a, *lloads);
    a64_cbz(a, A64_X0, *lgp, 1);
    a64_cbnz(a, A64_X1, *lloads, 1);
    a64_cbz(a, A64_W2, *lgp, 0);
    a64_cbnz(a, A64_W3, *lloads, 0);
    a64_bcond(a, A64_EQ, *lgp);
    a64_bcond(a, A64_NE, *lloads);
    a64_bcond(a, A64_LE, *lgp);
    a64_bcond(a, A64_HI, *lloads);
    a64_ret(a, A64_LR);
    a64_svc(a, 0x80);
    a64_adrp_label(a, A64_X0, *lgp);
    a64_add_imm12(a, A64_X0, A64_X0, 0, 0, 1, 0);

    a64_fmov_reg(a, A64_V0, A64_V1, 1);
    a64_fmov_reg(a, A64_V2, A64_V3, 0);
    a64_fadd(a, A64_V4, A64_V5, A64_V6, 1);
    a64_fadd(a, A64_V7, A64_V8, A64_V9, 0);
    a64_fmul(a, A64_V10, A64_V11, A64_V12, 1);
    a64_fdiv(a, A64_V13, A64_V14, A64_V15, 1);
    a64_fsub(a, A64_V16, A64_V17, A64_V18, 1);
    a64_fcmp(a, A64_V19, A64_V20, 1);
    a64_scvtf(a, A64_V21, A64_X22, 1);
    a64_scvtf(a, A64_V23, A64_W24, 0);
    a64_fcvtzs(a, A64_X25, A64_V26, 1);
    a64_fcvtzs(a, A64_W27, A64_V28, 0);
    a64_str_d(a, A64_V0, A64_X1, 24);
    a64_ldr_d(a, A64_V2, A64_X3, 16);
    a64_str_s(a, A64_V4, A64_X5, 4);
    a64_ldr_s(a, A64_V6, A64_X7, 0);
}

static void test_golden_match(void) {
    A64Asm a;
    a64_init(&a);
    int lgp, lloads, lbranch;
    emit_reference(&a, &lgp, &lloads, &lbranch);
    T_ASSERT_EQ_INT((int)(a.code.len / 4), 100);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);

    int mismatches = 0;
    for (size_t i = 0; i < 100; i++) {
        if (word_at(&a, i) != GOLDEN[i]) {
            if (mismatches < 8)
                fprintf(stderr, "  word %zu: got %08x want %08x\n",
                        i, word_at(&a, i), GOLDEN[i]);
            mismatches++;
        }
    }
    T_ASSERT_EQ_INT(mismatches, 0);
    a64_free(&a);
}

/* mov_imm64 materialization (not covered by the golden reference). */
static void test_mov_imm64(void) {
    A64Asm a;
    a64_init(&a);
    a64_mov_imm64(&a, A64_X0, 0);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xd2800000u);
    a64_mov_imm64(&a, A64_X0, 0xffff);
    T_ASSERT_EQ_INT(word_at(&a, 1), 0xd29fffe0u);
    a64_mov_imm64(&a, A64_X0, 0x10000);
    T_ASSERT_EQ_INT(word_at(&a, 2), 0xd2a00020u);

    /* All ones: movz ffff + three movk ffff. */
    a64_mov_imm64(&a, A64_X0, 0xffffffffffffffffull);
    T_ASSERT_EQ_INT(word_at(&a, 3), 0xd29fffe0u);
    T_ASSERT_EQ_INT(word_at(&a, 4), 0xf2bfffe0u);
    T_ASSERT_EQ_INT(word_at(&a, 5), 0xf2dfffe0u);
    T_ASSERT_EQ_INT(word_at(&a, 6), 0xf2ffffe0u);

    /* Sparse constant skips zero halfwords. */
    a64_mov_imm64(&a, A64_X0, 0x1234000000005678ull);
    T_ASSERT_EQ_INT(word_at(&a, 7), 0xd28acf00u); /* movz #0x5678 */
    T_ASSERT_EQ_INT(word_at(&a, 8), 0xf2e24680u); /* movk #0x1234, lsl 48 */
    T_ASSERT_EQ_INT((int)(a.code.len / 4), 9);

    /* Non-bitmask constants cannot be encoded as logical immediates. */
    T_ASSERT_EQ_INT(a64_and_imm(&a, A64_X0, A64_X1, 0x12345, 1), -1);
    a64_free(&a);
}

/* Synthetic boundary tests for branch/page fixups.  Labels are bound at a
 * real offset then their recorded position is overridden to create large
 * displacements without allocating a 128MB buffer. */

/* Emit b/bl at word 0; label initially bound at word 1. Returns label. */
static int branch_at_origin(A64Asm *a, int is_bl) {
    int l = a64_new_label(a);
    if (is_bl) a64_bl(a, l); else a64_b(a, l);
    a64_bind(a, l);                 /* pos = 4 */
    return l;
}

static void test_b26_boundaries(void) {
    /* Max forward: displacement 2^27-4 (in range), then exactly 2^27
     * (out of range). */
    A64Asm a;
    a64_init(&a);
    int l = branch_at_origin(&a, 0);
    a.labels[l].pos = (uint32_t)((1LL << 27) - 4);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    T_ASSERT_EQ_INT(word_at(&a, 0) & 0x03ffffffu, 0x01ffffffu);
    a64_free(&a);

    a64_init(&a);
    l = branch_at_origin(&a, 0);
    a.labels[l].pos = (uint32_t)((1LL << 27) + 4 - 4);  /* delta 2^27 */
    T_ASSERT_EQ_INT(a64_resolve(&a), -1);
    a64_free(&a);

    /* Max backward: branch word at 0x1000 targeting 0 → -4096 bytes;
     * exercise the sign-extended path at the ±128MB limit. */
    a64_init(&a);
    l = a64_new_label(&a);
    a64_bind(&a, l);                 /* pos 0 */
    while (a.code.len < 0x1000) a64_word(&a, 0xd503201fu); /* nop */
    a64_b(&a, l);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    uint32_t w = word_at(&a, 0x1000 / 4);
    T_ASSERT_EQ_INT(w & 0xfc000000u, 0x14000000u);
    T_ASSERT((int32_t)(w << 6) < 0);  /* displacement negative */
    a64_free(&a);

    /* Unaligned target → error. */
    a64_init(&a);
    l = branch_at_origin(&a, 0);
    a.labels[l].pos = 6;
    T_ASSERT_EQ_INT(a64_resolve(&a), -1);
    a64_free(&a);

    /* Unbound label → error. */
    a64_init(&a);
    l = a64_new_label(&a);
    a64_b(&a, l);
    T_ASSERT_EQ_INT(a64_resolve(&a), -1);
    a64_free(&a);
}

static void test_b19_boundaries(void) {
    A64Asm a;
    a64_init(&a);
    int l = a64_new_label(&a);
    a64_bcond(&a, A64_EQ, l);      /* word 0 */
    a64_bind(&a, l);                /* pos 4 */
    a.labels[l].pos = (uint32_t)((1LL << 20) - 4);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    /* ±1MB → word displacement ±2^18; max forward field is 2^18-1. */
    T_ASSERT_EQ_INT((word_at(&a, 0) >> 5) & 0x7ffffu, 0x3ffffu);
    a64_free(&a);

    a64_init(&a);
    l = a64_new_label(&a);
    a64_cbz(&a, A64_X0, l, 1);
    a64_bind(&a, l);
    a.labels[l].pos = (uint32_t)(1LL << 20);
    T_ASSERT_EQ_INT(a64_resolve(&a), -1);
    a64_free(&a);
}

static void test_adrp_boundaries(void) {
    /* adrp at word 0 to a label at the highest reachable forward page. */
    A64Asm a;
    a64_init(&a);
    int l = a64_new_label(&a);
    a64_adrp_label(&a, A64_X0, l);
    a64_bind(&a, l);
    /* pages = 2^20 - 1: immlo low 2 bits + immhi 19 bits roundtrip. */
    a.labels[l].pos = (uint32_t)(((int64_t)(1 << 20) - 1) << 12);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    uint32_t w = word_at(&a, 0);
    int64_t immlo = (w >> 29) & 3;
    int64_t immhi = (w >> 5) & 0x7ffff;
    int64_t pages = immlo | (immhi << 2);
    if (pages & (1LL << 20)) pages -= (1LL << 21);
    T_ASSERT_EQ_INT((int)pages, (int)((1LL << 20) - 1));
    a64_free(&a);

    /* Real backward ADRP across one page: label at 0, adrp at 0x1000 →
     * pages = -1, exercising sign extension of immlo/immhi. */
    a64_init(&a);
    l = a64_new_label(&a);
    a64_bind(&a, l);                  /* label pos 0 */
    while (a.code.len < 0x1000) a64_word(&a, 0xd503201fu);
    a64_adrp_label(&a, A64_X0, l);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    w = word_at(&a, 0x1000 / 4);
    immlo = (w >> 29) & 3;
    immhi = (w >> 5) & 0x7ffff;
    pages = immlo | (immhi << 2);
    if (pages & (1LL << 20)) pages -= (1LL << 21);
    T_ASSERT_EQ_INT((int)pages, -1);
    a64_free(&a);

    /* Any page delta between two 32-bit positions fits the signed 21-bit
     * ADRP field (max ±(2^20-1) pages), so an out-of-range pair cannot be
     * constructed inside one container; the resolver's bounds guard
     * exists for the field contract and future wider offsets.  Verify the
     * encoder still rejects a direct illegal value instead: adrp to a
     * bogus unbound label fails loudly. */
    a64_init(&a);
    l = a64_new_label(&a);
    a64_adrp_label(&a, A64_X0, l);
    /* never bound */
    T_ASSERT_EQ_INT(a64_resolve(&a), -1);
    a64_free(&a);
}

/* Pair address modes: signed-offset / post-index / pre-index.  The
 * prologue/epilogue words are the canonical clang-emitted frame pair
 * (post-index LDP is what restores FP/LR after a pre-index STP frame). */
static void test_pair_modes(void) {
    A64Asm a;
    a64_init(&a);
    /* Canonical frame: stp x29,x30,[sp,#-16]! / ldp x29,x30,[sp],#16. */
    a64_stp64(&a, A64_FP, A64_LR, A64_SP, -16, A64_PAIR_PRE);
    a64_ldp64(&a, A64_FP, A64_LR, A64_SP, 16, A64_PAIR_POST);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xA9BF7BFDu);
    T_ASSERT_EQ_INT(word_at(&a, 1), 0xA8C17BFDu);

    /* Offset mode carries no writeback; pre-index LDP is a distinct word
     * (regression: post used to be mis-encoded as pre, restoring FP/LR
     * from the caller's frame and returning into dyld). */
    a64_ldp64(&a, A64_X0, A64_X1, A64_SP, 16, A64_PAIR_OFFSET);
    a64_ldp64(&a, A64_X0, A64_X1, A64_SP, 16, A64_PAIR_PRE);
    a64_ldp64(&a, A64_X0, A64_X1, A64_SP, 16, A64_PAIR_POST);
    T_ASSERT_EQ_INT(word_at(&a, 2), 0xA94107E0u);
    T_ASSERT_EQ_INT(word_at(&a, 3), 0xA9C107E0u);
    T_ASSERT_EQ_INT(word_at(&a, 4), 0xA8C107E0u);

    /* 32-bit pairs follow the same mode pattern. */
    a64_stp32(&a, A64_W0, A64_W1, A64_SP, -4, A64_PAIR_POST);
    a64_ldp32(&a, A64_W0, A64_W1, A64_SP, 4, A64_PAIR_POST);
    T_ASSERT_EQ_INT(word_at(&a, 5), 0x28Bf87e0u);
    T_ASSERT_EQ_INT(word_at(&a, 6), 0x28c087e0u);
    a64_free(&a);
}

static void test_umulh(void) {
    A64Asm a;
    a64_init(&a);
    /* `umulh x0, x1, x2`, verified against clang's integrated assembler. */
    a64_umulh(&a, A64_X0, A64_X1, A64_X2);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x9BC27C20u);
    a64_free(&a);
}

static void test_indexed_encoders(void) {
    A64Asm a;
    a64_init(&a);
    /* Verify canonical ARMv8-A encodings for pre/post-index single-reg loads/stores */
    a64_str64_idx(&a, A64_X0, A64_SP, -16, A64_IDX_PRE);  /* str x0, [sp, #-16]! */
    a64_ldr64_idx(&a, A64_X0, A64_SP,  16, A64_IDX_POST); /* ldr x0, [sp], #16   */
    a64_ldr_d_idx(&a, A64_V1, A64_X3,   8, A64_IDX_POST); /* ldr d1, [x3], #8    */
    a64_str_s_idx(&a, A64_V2, A64_X4,  -4, A64_IDX_PRE);  /* str s2, [x4, #-4]!  */
    a64_ldrsw_idx(&a, A64_X2, A64_X4,  12, A64_IDX_POST); /* ldrsw x2, [x4], #12 */
    a64_str_q_idx(&a, A64_V0, A64_X1,  16, A64_IDX_POST); /* str q0, [x1], #16   */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF81F0FE0u);
    T_ASSERT_EQ_INT(word_at(&a, 1), 0xF84107E0u);
    T_ASSERT_EQ_INT(word_at(&a, 2), 0xFC408461u);
    T_ASSERT_EQ_INT(word_at(&a, 3), 0xBC1FCC82u);
    T_ASSERT_EQ_INT(word_at(&a, 4), 0xB880C482u);
    T_ASSERT_EQ_INT(word_at(&a, 5), 0x3C810420u);
    a64_free(&a);
}

static void test_auto_inc_dec_modes(void) {
    A64Asm a;

    /* 1. PRE_INC: add x1, x1, #8 ; ldr x0, [x1, #0] -> ldr x0, [x1, #8]! */
    a64_init(&a);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF8408C20u); /* ldr x0, [x1, #8]! */
    a64_free(&a);

    /* 2. PRE_DEC: sub x1, x1, #8 ; str x0, [x1, #0] -> str x0, [x1, #-8]! */
    a64_init(&a);
    a64_sub_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_str64(&a, A64_X0, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF81F8C20u); /* str x0, [x1, #-8]! */
    a64_free(&a);

    /* 3. POST_INC with intervening independent op: ldr x0, [x1] ; add x2, x2, x0 ; add x1, x1, #12 */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_add_reg(&a, A64_X2, A64_X2, A64_X0, A64_LSL, 0, 1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 12, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF840C420u); /* ldr x0, [x1], #12 */
    a64_free(&a);

    /* 4. POST_DEC: str w0, [x1] ; sub x1, x1, #4 -> str w0, [x1], #-4 */
    a64_init(&a);
    a64_str32(&a, A64_W0, A64_X1, 0);
    a64_sub_imm12(&a, A64_X1, A64_X1, 4, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xB81FC420u); /* str w0, [x1], #-4 */
    a64_free(&a);

    /* 5. PRE_MODIFY via mem(disp==delta) before inc: ldr x0, [x1, #16] ; add x1, x1, #16 -> ldr x0, [x1, #16]! */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X1, 16);
    a64_add_imm12(&a, A64_X1, A64_X1, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF8410C20u); /* ldr x0, [x1, #16]! */
    a64_free(&a);

    /* 6. POST_MODIFY via inc before mem(disp==-delta): add x1, x1, #8 ; ldur x0, [x1, #-8] -> ldr x0, [x1], #8 */
    a64_init(&a);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_ldur64(&a, A64_X0, A64_X1, -8);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF8408420u); /* ldr x0, [x1], #8 */
    a64_free(&a);

    /* 7. simm9 boundaries: -256 and +255 MUST merge; +256 and -257 MUST NOT merge */
    a64_init(&a);
    a64_sub_imm12(&a, A64_X1, A64_X1, 256, 0, 1, 0);
    a64_ldr8(&a, A64_W0, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x38500C20u); /* ldrb w0, [x1, #-256]! */
    a64_free(&a);

    a64_init(&a);
    a64_ldr8(&a, A64_W0, A64_X1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 255, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x384FF420u); /* ldrb w0, [x1], #255 */
    a64_free(&a);

    a64_init(&a);
    a64_ldr8(&a, A64_W0, A64_X1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 256, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    a64_init(&a);
    a64_sub_imm12(&a, A64_X1, A64_X1, 257, 0, 1, 0);
    a64_ldr8(&a, A64_W0, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 8. FP S / D / Q loads & stores */
    a64_init(&a);
    a64_ldr_d(&a, A64_V0, A64_X1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_str_s(&a, A64_V1, A64_X2, 0);
    a64_sub_imm12(&a, A64_X2, A64_X2, 4, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 2);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xFC408420u); /* ldr d0, [x1], #8 */
    T_ASSERT_EQ_INT(word_at(&a, 1), 0xBC1FC441u); /* str s1, [x2], #-4 */
    a64_free(&a);

    /* 9. Pair LDP/STP merge */
    a64_init(&a);
    a64_ldp64(&a, A64_X2, A64_X3, A64_X1, 0, A64_PAIR_OFFSET);
    a64_add_imm12(&a, A64_X1, A64_X1, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xA8C10C22u); /* ldp x2, x3, [x1], #16 */
    a64_free(&a);

    /* 10. 3-op copy-back: add x5, x7, #8 ; ldr x2, [x5] ; mov x7, x5 (x5 dead) -> ldr x2, [x7, #8]! */
    a64_init(&a);
    a64_add_imm12(&a, A64_X5, A64_X7, 8, 0, 1, 0);
    a64_ldr64(&a, A64_X2, A64_X5, 0);
    a64_mov_reg(&a, A64_X7, A64_X5, 1);
    a64_mov_reg(&a, A64_X0, A64_X2, 1);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF8408CE2u); /* ldr x2, [x7, #8]! */
    a64_free(&a);

    /* 11. 3-op copy-back MUST NOT merge if x5 is still live after mov x7, x5 */
    a64_init(&a);
    a64_add_imm12(&a, A64_X5, A64_X7, 8, 0, 1, 0);
    a64_ldr64(&a, A64_X2, A64_X5, 0);
    a64_mov_reg(&a, A64_X7, A64_X5, 1);
    a64_add_reg(&a, A64_X0, A64_X2, A64_X5, A64_LSL, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);
}

static void test_auto_inc_dec_safety(void) {
    A64Asm a;

    /* 1. Rt == Xn writeback hazard (LDR and STR) MUST NOT merge */
    a64_init(&a);
    a64_ldr64(&a, A64_X1, A64_X1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    a64_init(&a);
    a64_sub_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_str64(&a, A64_X1, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* Pair Rt2 == Xn MUST NOT merge */
    a64_init(&a);
    a64_ldp64(&a, A64_X2, A64_X1, A64_X1, 0, A64_PAIR_OFFSET);
    a64_add_imm12(&a, A64_X1, A64_X1, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 2. Flag-setting ADDS / SUBS MUST NOT merge */
    a64_init(&a);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 1); /* adds */
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_sub_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 1); /* subs */
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 3. 32-bit ADD W1, W1, #8 MUST NOT merge (zero-extends low 32 bits) */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_add_imm12(&a, A64_W1, A64_W1, 8, 0, 0, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 4. Intervening read of old Xn MUST NOT merge */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_mov_reg(&a, A64_X2, A64_X1, 1); /* reads old x1! */
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 5. SP alignment & adjacency protection */
    a64_init(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 8, 0, 1, 0); /* 8 not multiple of 16 */
    a64_str64(&a, A64_X0, A64_SP, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    a64_init(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_mov_reg(&a, A64_X2, A64_X3, 1); /* non-adjacent SP! */
    a64_str64(&a, A64_X0, A64_SP, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    a64_init(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0); /* adjacent & 16-aligned -> OK */
    a64_str64(&a, A64_X0, A64_SP, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF81F0FE0u); /* str x0, [sp, #-16]! */
    a64_free(&a);

    /* 6. Label boundary protection + branch fixup remapping after compaction */
    a64_init(&a);
    int Lmid = a64_new_label(&a);
    int Lend = a64_new_label(&a);
    a64_cbz(&a, A64_X0, Lend, 1);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0);
    a64_bind(&a, Lmid); /* label splits inc and mem -> MUST NOT merge */
    a64_ldr64(&a, A64_X2, A64_X1, 0);
    a64_add_imm12(&a, A64_X1, A64_X1, 8, 0, 1, 0); /* same BB as ldr -> merges! */
    a64_bind(&a, Lend);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    /* cbz at 0, add at 4, Lmid at 8 (ldr x2,[x1],#8), Lend at 12 (ret) -> cbz +12 bytes (+3 words) */
    T_ASSERT_EQ_INT(a.code.len, 16);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xB4000060u); /* cbz x0, +12 */
    T_ASSERT_EQ_INT(word_at(&a, 2), 0xF8408422u); /* ldr x2, [x1], #8 */
    a64_free(&a);

    /* 7. ADRP+ADD fixup pinning MUST NOT touch the +4 ADD */
    a64_init(&a);
    int Lsym = a64_new_label(&a);
    a64_adrp_add_label(&a, A64_X1, Lsym);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_bind(&a, Lsym);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_auto_inc_dec(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    a64_free(&a);
}


static void test_compare_elim(void) {
    A64Asm a;

    /* 1. 32-bit ADD imm + CMP #0 + B.LT -> ADDS + B.MI (exact even on signed ovf) */
    a64_init(&a);
    int L1 = a64_new_label(&a);
    a64_add_imm12(&a, A64_W0, A64_W1, 5, 0, 0, 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_bcond(&a, A64_LT, L1);
    a64_movz(&a, A64_W0, 1, 0, 0);
    a64_bind(&a, L1);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    T_ASSERT_EQ_INT(a.code.len, 16);
    /* word 0: adds w0, w1, #5 (bit 29 set) */
    T_ASSERT_EQ_INT((word_at(&a, 0) & (1u << 29)) != 0, 1);
    /* word 1: b.mi (cond == A64_MI == 4) */
    T_ASSERT_EQ_INT(word_at(&a, 1) & 0xFu, (uint32_t)A64_MI);
    a64_free(&a);

    /* 2. 64-bit SUB reg + CMP #0 + B.GE -> SUBS + B.PL */
    a64_init(&a);
    int L2 = a64_new_label(&a);
    a64_sub_reg(&a, A64_X0, A64_X1, A64_X2, A64_LSL, 0, 1, 0);
    a64_cmp_imm12(&a, A64_X0, 0, 0, 1);
    a64_bcond(&a, A64_GE, L2);
    a64_movz(&a, A64_X0, 0, 0, 1);
    a64_bind(&a, L2);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    T_ASSERT_EQ_INT(a.code.len, 16);
    T_ASSERT_EQ_INT((word_at(&a, 0) & (1u << 29)) != 0, 1);
    T_ASSERT_EQ_INT(word_at(&a, 1) & 0xFu, (uint32_t)A64_PL);
    a64_free(&a);

    /* 3. AND reg + TST r, r + B.LE -> ANDS + B.LE (ANDS guarantees V==0) */
    a64_init(&a);
    int L3 = a64_new_label(&a);
    a64_and_reg(&a, A64_X0, A64_X1, A64_X2, 1);
    a64_tst_reg(&a, A64_X0, A64_X0, 1);
    a64_bcond(&a, A64_LE, L3);
    a64_movz(&a, A64_X0, 7, 0, 1);
    a64_bind(&a, L3);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    T_ASSERT_EQ_INT(a.code.len, 16);
    T_ASSERT_EQ_INT((word_at(&a, 0) >> 29) & 3u, 3u); /* ANDS */
    T_ASSERT_EQ_INT(word_at(&a, 1) & 0xFu, (uint32_t)A64_LE);
    a64_free(&a);

    /* 4. AND imm + CMP #0 + CSET NE -> ANDS imm + CSET NE */
    a64_init(&a);
    T_ASSERT_EQ_INT(a64_and_imm(&a, A64_W0, A64_W1, 0xFFu, 0), 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_cset(&a, A64_W0, A64_NE, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    T_ASSERT_EQ_INT((word_at(&a, 0) >> 29) & 3u, 3u); /* ANDS imm */
    a64_free(&a);

    /* 5. ADD + CMP #0 + CSET LT -> ADDS + CSET MI (CSINC cond GE -> PL) */
    a64_init(&a);
    a64_add_reg(&a, A64_W0, A64_W1, A64_W2, A64_LSL, 0, 0, 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_cset(&a, A64_W0, A64_LT, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    T_ASSERT_EQ_INT((word_at(&a, 1) >> 12) & 0xFu, (uint32_t)A64_PL);
    a64_free(&a);

    /* 6. SAFETY: ADD + CMP #0 + B.LE MUST NOT eliminate (V may be 1 on ovf) */
    a64_init(&a);
    int L6 = a64_new_label(&a);
    a64_add_reg(&a, A64_W0, A64_W1, A64_W2, A64_LSL, 0, 0, 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_bcond(&a, A64_LE, L6);
    a64_bind(&a, L6);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 7. SAFETY: SUB + CMP #0 + B.CS (unsigned >=) MUST NOT eliminate */
    a64_init(&a);
    int L7 = a64_new_label(&a);
    a64_sub_reg(&a, A64_W0, A64_W1, A64_W2, A64_LSL, 0, 0, 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_bcond(&a, A64_CS, L7);
    a64_bind(&a, L7);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 8. SAFETY: Width mismatch (32-bit ADD + 64-bit CMP) MUST NOT eliminate */
    a64_init(&a);
    int L8 = a64_new_label(&a);
    a64_add_imm12(&a, A64_W0, A64_W1, 1, 0, 0, 0);
    a64_cmp_imm12(&a, A64_X0, 0, 0, 1);
    a64_bcond(&a, A64_EQ, L8);
    a64_bind(&a, L8);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 9. SAFETY: Intervening NZCV clobber MUST NOT eliminate */
    a64_init(&a);
    int L9 = a64_new_label(&a);
    a64_add_imm12(&a, A64_W0, A64_W1, 1, 0, 0, 0);
    a64_cmp_imm12(&a, A64_W2, 3, 0, 0);
    a64_cmp_imm12(&a, A64_W0, 0, 0, 0);
    a64_bcond(&a, A64_EQ, L9);
    a64_bind(&a, L9);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_compare_elim(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);
}

static void test_cprop_registers(void) {
    A64Asm a;

    /* 1. GP 64-bit copy chain + reverse copy deletion + operand rewrite */
    a64_init(&a);
    a64_mov_reg(&a, A64_X1, A64_X0, 1);
    a64_mov_reg(&a, A64_X2, A64_X1, 1); /* rewritten to mov x2, x0 */
    a64_mov_reg(&a, A64_X0, A64_X2, 1); /* redundant reverse copy -> deleted */
    a64_add_reg(&a, A64_X3, A64_X2, A64_X1, A64_LSL, 0, 1, 0); /* -> add x3, x0, x0 */
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_cprop_registers(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 3);
    T_ASSERT_EQ_INT(a.code.len, 16);
    /* word 2: add x3, x0, x0 */
    T_ASSERT_EQ_INT((word_at(&a, 2) >> 5) & 31u, (uint32_t)A64_X0);
    T_ASSERT_EQ_INT((word_at(&a, 2) >> 16) & 31u, (uint32_t)A64_X0);
    a64_free(&a);

    /* 2. Redef of oldest member keeps remaining class members linked */
    a64_init(&a);
    a64_mov_reg(&a, A64_X1, A64_X0, 1);
    a64_mov_reg(&a, A64_X2, A64_X1, 1);
    a64_movz(&a, A64_X0, 42, 0, 1);     /* kills x0; x1 and x2 still equal! */
    a64_add_reg(&a, A64_X3, A64_X2, A64_X0, A64_LSL, 0, 1, 0); /* x2 -> x1 */
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_cprop_registers(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 1);
    T_ASSERT_EQ_INT((word_at(&a, 3) >> 5) & 31u, (uint32_t)A64_X1);
    T_ASSERT_EQ_INT((word_at(&a, 3) >> 16) & 31u, (uint32_t)A64_X0);
    a64_free(&a);

    /* 3. BL invalidates caller-saved x0..x18 but preserves callee-saved x19..x28 */
    a64_init(&a);
    int Lfn = a64_new_label(&a);
    a64_mov_reg(&a, A64_X1, A64_X0, 1);
    a64_mov_reg(&a, A64_X20, A64_X19, 1);
    a64_bl(&a, Lfn);
    a64_add_reg(&a, A64_X2, A64_X1, A64_X20, A64_LSL, 0, 1, 0);
    a64_ret(&a, A64_LR);
    a64_bind(&a, Lfn);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_cprop_registers(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    /* rn stays x1 (caller-saved killed by bl), rm becomes x19 (callee-saved survived) */
    T_ASSERT_EQ_INT((word_at(&a, 3) >> 5) & 31u, (uint32_t)A64_X1);
    T_ASSERT_EQ_INT((word_at(&a, 3) >> 16) & 31u, (uint32_t)A64_X19);
    a64_free(&a);

    /* 4. FP copy propagation & redundant fmov deletion */
    a64_init(&a);
    a64_fmov_reg(&a, A64_V1, A64_V0, 1);
    a64_fmov_reg(&a, A64_V1, A64_V0, 1); /* redundant -> deleted */
    a64_fadd(&a, A64_V2, A64_V1, A64_V1, 1); /* -> fadd d2, d0, d0 */
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_cprop_registers(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 2);
    T_ASSERT_EQ_INT(a.code.len, 12);
    T_ASSERT_EQ_INT((word_at(&a, 1) >> 5) & 31u, (uint32_t)A64_V0);
    T_ASSERT_EQ_INT((word_at(&a, 1) >> 16) & 31u, (uint32_t)A64_V0);
    a64_free(&a);

    /* 5. SAFETY: 32-bit mov w1, w0 MUST NOT be deleted if x1 not known zext32,
     *    and MUST NOT rewrite 64-bit use of x1 to x0. */
    a64_init(&a);
    a64_mov_reg(&a, A64_W1, A64_W0, 0);
    a64_add_reg(&a, A64_X2, A64_X1, A64_X1, A64_LSL, 0, 1, 0); /* 64-bit use */
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_cprop_registers(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT((word_at(&a, 1) >> 5) & 31u, (uint32_t)A64_X1);
    a64_free(&a);
}

static void test_combine_stack_adjustments(void) {
    A64Asm a;

    /* 1. Adjacent sub sp, #16; sub sp, #32 -> sub sp, #48 */
    a64_init(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_sub_imm12(&a, A64_SP, A64_SP, 32, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* sub sp, sp, #48 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xD100C3FFu);
    a64_free(&a);

    /* 2. Cancelling add sp, #16; sub sp, #16 -> both eliminated (delta == 0) */
    a64_init(&a);
    a64_add_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 4);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xD65F03C0u);
    a64_free(&a);

    /* 3. Net non-zero add sp, #32; sub sp, #16 -> add sp, #16 */
    a64_init(&a);
    a64_add_imm12(&a, A64_SP, A64_SP, 32, 0, 1, 0);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x910043FFu);
    a64_free(&a);

    /* 4. Delaying add sp, #16 across ldr x0, [sp, #0] shifts offset to #16 */
    a64_init(&a);
    a64_add_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_SP, 0);
    a64_add_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    /* ldr x0, [sp, #16] (imm12 = 16/8 = 2) followed by add sp, sp, #32 */
    T_ASSERT_EQ_INT((word_at(&a, 0) >> 10) & 0xFFFu, 2u);
    T_ASSERT_EQ_INT(word_at(&a, 1), 0x910083FFu);
    a64_free(&a);

    /* 5. SAFETY: must NOT combine across BL (call) */
    a64_init(&a);
    int Lcal = a64_new_label(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_bl(&a, Lcal);
    a64_add_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    a64_bind(&a, Lcal);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 6. SAFETY: must NOT move sub sp past ldr [sp, #0] */
    a64_init(&a);
    a64_sub_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_SP, 0);
    a64_add_imm12(&a, A64_SP, A64_SP, 16, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_combine_stack_adjustments(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);
}

static void test_dse(void) {
    A64Asm a;
    A64PrivSlot slots[1] = { { A64_FP, -16, 8 } };

    /* 1. Overwritten-before-read dead store to private spill slot */
    a64_init(&a);
    a64_stur64(&a, A64_X0, A64_FP, -16);
    a64_stur64(&a, A64_X1, A64_FP, -16);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_dse(&a, 0, (uint32_t)a.code.len, NULL, 0, slots, 1, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* Remaining store is x1 */
    T_ASSERT_EQ_INT(word_at(&a, 0) & 31u, (uint32_t)A64_X1);
    a64_free(&a);

    /* 2. Redundant load-then-store writeback of unmodified reg */
    a64_init(&a);
    a64_ldur64(&a, A64_X0, A64_FP, -16);
    a64_add_imm12(&a, A64_X2, A64_X0, 5, 0, 1, 0);
    a64_stur64(&a, A64_X0, A64_FP, -16);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_dse(&a, 0, (uint32_t)a.code.len, NULL, 0, slots, 1, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    a64_free(&a);

    /* 3. SAFETY: store read by intervening load must NOT be deleted */
    a64_init(&a);
    a64_stur64(&a, A64_X0, A64_FP, -16);
    a64_ldur64(&a, A64_X2, A64_FP, -16);
    a64_stur64(&a, A64_X1, A64_FP, -16);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_dse(&a, 0, (uint32_t)a.code.len, NULL, 0, slots, 1, NULL), 0);
    a64_free(&a);

    /* 4. SAFETY: store to non-private slot (e.g. address-taken / outgoing arg) must NOT be deleted */
    a64_init(&a);
    a64_stur64(&a, A64_X0, A64_FP, -32);
    a64_stur64(&a, A64_X1, A64_FP, -32);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_dse(&a, 0, (uint32_t)a.code.len, NULL, 0, slots, 1, NULL), 0);
    a64_free(&a);

    /* 5. SAFETY: load-modify-store must NOT delete modified writeback */
    a64_init(&a);
    a64_ldur64(&a, A64_X0, A64_FP, -16);
    a64_add_imm12(&a, A64_X0, A64_X0, 1, 0, 1, 0);
    a64_stur64(&a, A64_X0, A64_FP, -16);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_dse(&a, 0, (uint32_t)a.code.len, NULL, 0, slots, 1, NULL), 0);
    a64_free(&a);
}

static void test_if_conversion2(void) {
    A64Asm a;

    /* 1. Short triangle: b.eq L; mov w0, w1; L: -> csel w0, w1, w0, ne */
    a64_init(&a);
    int L1 = a64_new_label(&a);
    a64_bcond(&a, A64_EQ, L1);
    a64_mov_reg(&a, A64_W0, A64_W1, 0);
    a64_bind(&a, L1);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* CSEL w0, w1, w0, NE: 0x1A801020 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x1A801020u);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    a64_free(&a);

    /* 2. Short triangle increment: b.ne L; add w0, w0, #1; L: -> csinc w0, w0, w0, ne */
    a64_init(&a);
    int L2 = a64_new_label(&a);
    a64_bcond(&a, A64_NE, L2);
    a64_add_imm12(&a, A64_W0, A64_W0, 1, 0, 0, 0);
    a64_bind(&a, L2);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* CSINC w0, w0, w0, NE: 0x1A801400 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x1A801400u);
    a64_free(&a);

    /* 3. Short diamond: b.eq Le; mov x0, x1; b Lj; Le: mov x0, x2; Lj: -> csel x0, x1, x2, ne */
    a64_init(&a);
    int Le = a64_new_label(&a);
    int Lj = a64_new_label(&a);
    a64_bcond(&a, A64_EQ, Le);
    a64_mov_reg(&a, A64_X0, A64_X1, 1);
    a64_b(&a, Lj);
    a64_bind(&a, Le);
    a64_mov_reg(&a, A64_X0, A64_X2, 1);
    a64_bind(&a, Lj);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* CSEL x0, x1, x2, NE: 0x9A821020 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0x9A821020u);
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    a64_free(&a);

    /* 4. SAFETY: reject memory load inside branch body */
    a64_init(&a);
    int L4 = a64_new_label(&a);
    a64_bcond(&a, A64_EQ, L4);
    a64_ldr64(&a, A64_X0, A64_X1, 0);
    a64_bind(&a, L4);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 5. SAFETY: reject division inside branch body */
    a64_init(&a);
    int L5 = a64_new_label(&a);
    a64_bcond(&a, A64_EQ, L5);
    a64_sdiv(&a, A64_W0, A64_W1, A64_W2, 0);
    a64_bind(&a, L5);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);

    /* 6. SAFETY: reject diamond whose else-label has multiple incoming branches */
    a64_init(&a);
    int Le2 = a64_new_label(&a);
    int Lj2 = a64_new_label(&a);
    a64_bcond(&a, A64_LT, Le2);
    a64_bcond(&a, A64_EQ, Le2);
    a64_mov_reg(&a, A64_X0, A64_X1, 1);
    a64_b(&a, Lj2);
    a64_bind(&a, Le2);
    a64_mov_reg(&a, A64_X0, A64_X2, 1);
    a64_bind(&a, Lj2);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_if_conversion2(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    a64_free(&a);
}


static void test_fold_mem_offsets(void) {
    A64Asm a;

    /* 1. Basic ADD + LDR folding & dead ADD deletion (x9 caller-saved dead at ret) */
    a64_init(&a);
    a64_add_imm12(&a, A64_X9, A64_X0, 16, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X9, 8);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 2);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* LDR X0, [X0, #24]: 0xF9400C00 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF9400C00u);
    a64_free(&a);

    /* 2. SUB + LDR -> signed 9-bit LDUR [-256..255] */
    a64_init(&a);
    a64_sub_imm12(&a, A64_X9, A64_X0, 16, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X9, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 2);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* LDUR X0, [X0, #-16]: 0xF85F0000 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF85F0000u);
    a64_free(&a);

    /* 3. 12-bit scaled boundary: 32760 (4095*8) folds; 32768 out-of-range does NOT fold */
    a64_init(&a);
    /* 32760 = (7 << 12) + 4088 -> two chained ADDs: 28672 + 4088 = 32760 */
    a64_add_imm12(&a, A64_X9, A64_X0, 7, 1, 1, 0);
    a64_add_imm12(&a, A64_X10, A64_X9, 4088, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X10, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 3);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* LDR X0, [X0, #32760]: imm12 = 4095 (0xFFF) -> 0xF97FFC00 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF97FFC00u);
    a64_free(&a);

    /* Out of range: 8 << 12 = 32768 > 4095*8 -> must NOT fold or delete */
    a64_init(&a);
    a64_add_imm12(&a, A64_X9, A64_X0, 8, 1, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X9, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a.code.len, 12);
    a64_free(&a);

    /* 4. 9-bit signed LDUR boundary: -256 fits, -264 does NOT fold */
    a64_init(&a);
    a64_sub_imm12(&a, A64_X9, A64_X0, 256, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X9, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 2);
    T_ASSERT_EQ_INT(a.code.len, 8);
    /* LDUR X0, [X0, #-256]: imm9=0x100 -> 0xF8500000 */
    T_ASSERT_EQ_INT(word_at(&a, 0), 0xF8500000u);
    a64_free(&a);

    a64_init(&a);
    a64_sub_imm12(&a, A64_X9, A64_X0, 264, 0, 1, 0);
    a64_ldr64(&a, A64_X0, A64_X9, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a.code.len, 12);
    a64_free(&a);

    /* 5. Cross-BB dominating path folding */
    a64_init(&a);
    int Lskip = a64_new_label(&a);
    a64_add_imm12(&a, A64_X9, A64_X0, 16, 0, 1, 0);
    a64_cbz(&a, A64_X1, Lskip, 1);
    a64_ldr64(&a, A64_X0, A64_X9, 8);
    a64_ret(&a, A64_LR);
    a64_bind(&a, Lskip);
    a64_ldr64(&a, A64_X0, A64_X9, 16);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) >= 3);
    T_ASSERT_EQ_INT(a.code.len, 20); /* ADD deleted, 5 insns left */
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    a64_free(&a);

    /* 6. SAFETY: ADDS with live NZCV must NOT delete ADDS */
    a64_init(&a);
    int Lnz = a64_new_label(&a);
    a64_add_imm12(&a, A64_X9, A64_X0, 8, 0, 1, 1); /* ADDS X9, X0, #8 */
    a64_ldr64(&a, A64_X2, A64_X9, 0);
    a64_bcond(&a, A64_EQ, Lnz);
    a64_mov_reg(&a, A64_X0, A64_X2, 1);
    a64_bind(&a, Lnz);
    a64_ret(&a, A64_LR);
    T_ASSERT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL) == 1);
    T_ASSERT_EQ_INT(a.code.len, 20); /* ADDS kept! */
    T_ASSERT_EQ_INT(a64_resolve(&a), 0);
    a64_free(&a);

    /* 7. SAFETY: base redefined before use (and live) must NOT fold */
    a64_init(&a);
    a64_add_imm12(&a, A64_X9, A64_X0, 8, 0, 1, 0);
    a64_add_imm12(&a, A64_X0, A64_X0, 1, 0, 1, 0);
    a64_ldr64(&a, A64_X2, A64_X9, 0);
    a64_add_reg(&a, A64_X0, A64_X0, A64_X2, A64_LSL, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_fold_mem_offsets(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a.code.len, 20);
    a64_free(&a);
}

static void test_schedule_fusion(void) {
    A64Asm a;

    /* 1. Adjacent 64-bit LDRs at consecutive offsets -> LDP */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X2, 0);
    a64_ldr64(&a, A64_X1, A64_X2, 8);
    a64_add_reg(&a, A64_X0, A64_X0, A64_X1, A64_LSL, 0, 1, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_schedule_fusion(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    {
        uint32_t w0 = (uint32_t)(uint8_t)a.code.data[0]
                    | ((uint32_t)(uint8_t)a.code.data[1] << 8)
                    | ((uint32_t)(uint8_t)a.code.data[2] << 16)
                    | ((uint32_t)(uint8_t)a.code.data[3] << 24);
        /* LDP X0, X1, [X2, #0] */
        T_ASSERT((w0 & 0xFFC00000u) == 0xA9400000u);
    }
    a64_free(&a);

    /* 2. Reorderable 32-bit STRs (reverse offset order, independent ALU between) -> STP */
    a64_init(&a);
    a64_str32(&a, A64_X0, A64_X2, 4);
    a64_add_imm12(&a, A64_X3, A64_X4, 1, 0, 0, 0);
    a64_str32(&a, A64_X1, A64_X2, 0);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_schedule_fusion(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 1);
    T_ASSERT_EQ_INT(a.code.len, 12);
    a64_free(&a);

    /* 3. NEGATIVE: intervening store blocks LDR pairing */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X2, 0);
    a64_str64(&a, A64_X5, A64_X6, 0);
    a64_ldr64(&a, A64_X1, A64_X2, 8);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_schedule_fusion(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a.code.len, 16);
    a64_free(&a);

    /* 4. NEGATIVE: LDP with Rt1 == Rt2 is UNPREDICTABLE in ARMv8-A -> refuse */
    a64_init(&a);
    a64_ldr64(&a, A64_X0, A64_X2, 0);
    a64_ldr64(&a, A64_X0, A64_X2, 8);
    a64_ret(&a, A64_LR);
    T_ASSERT_EQ_INT(a64_schedule_fusion(&a, 0, (uint32_t)a.code.len, NULL, 0, NULL), 0);
    T_ASSERT_EQ_INT(a.code.len, 12);
    a64_free(&a);
}

int main(void) {
    test_golden_match();
    test_mov_imm64();
    test_umulh();
    test_pair_modes();
    test_b26_boundaries();
    test_b19_boundaries();
    test_adrp_boundaries();
    test_indexed_encoders();
    test_auto_inc_dec_modes();
    test_auto_inc_dec_safety();
    test_compare_elim();
    test_cprop_registers();
    test_combine_stack_adjustments();
    test_dse();
    test_if_conversion2();
    test_fold_mem_offsets();
    test_schedule_fusion();
    return t_finalize();
}
