#include "fakecc/a64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================== */
/* Local label assembler                                               */
/* ================================================================== */

void a64_init(A64Asm *a) {
    buffer_init(&a->code);
    a->labels = NULL;
    a->nlabels = a->cap_labels = 0;
    a->fixups = NULL;
    a->nfixups = a->cap_fixups = 0;
    a->lab_order = NULL;
    a->n_lab_order = a->cap_lab_order = 0;
    a->base_off = 0;
    a->wide_cond = 0;
}

void a64_free(A64Asm *a) {
    buffer_free(&a->code);
    free(a->labels);
    free(a->fixups);
    free(a->lab_order);
    a->labels = NULL;
    a->fixups = NULL;
    a->lab_order = NULL;
    a->n_lab_order = a->cap_lab_order = 0;
}

void a64_word(A64Asm *a, uint32_t w) {
    buffer_append(&a->code, (const char *)&w, 4);
}

int a64_new_label(A64Asm *a) {
    if (a->nlabels == a->cap_labels) {
        a->cap_labels = a->cap_labels ? a->cap_labels * 2 : 8;
        a->labels = xrealloc(a->labels, a->cap_labels * sizeof(A64LabelSlot));
    }
    int id = (int)a->nlabels++;
    a->labels[id].pos = 0;
    a->labels[id].bound = 0;
    return id;
}

void a64_bind(A64Asm *a, int label) {
    int rebind = a->labels[label].bound;
    a->labels[label].pos = (uint32_t)a->code.len;
    a->labels[label].bound = 1;
    if (rebind) {
        /* Bound again: drop the stale entry; it is re-appended below at the
         * position matching the new (current end) offset. */
        size_t w = 0;
        for (size_t i = 0; i < a->n_lab_order; i++)
            if (a->lab_order[i] != label) a->lab_order[w++] = a->lab_order[i];
        a->n_lab_order = w;
    }
    if (a->n_lab_order == a->cap_lab_order) {
        a->cap_lab_order = a->cap_lab_order ? a->cap_lab_order * 2 : 8;
        a->lab_order = xrealloc(a->lab_order, a->cap_lab_order * sizeof(int));
    }
    a->lab_order[a->n_lab_order++] = label;
}

/* Record a fixup for the word just emitted at byte offset `at`. */
static void add_fixup_at(A64Asm *a, int kind, int rd, int label, uint32_t at) {
    if (a->nfixups == a->cap_fixups) {
        a->cap_fixups = a->cap_fixups ? a->cap_fixups * 2 : 16;
        a->fixups = xrealloc(a->fixups, a->cap_fixups * sizeof(A64Fixup));
    }
    A64Fixup *f = &a->fixups[a->nfixups++];
    f->kind = kind;
    f->at = at;
    f->label = label;
    f->rd = rd;
}

/* Emit a word and record a fixup against that word's own offset. */
static void word_with_fixup(A64Asm *a, uint32_t w, int kind, int rd, int label) {
    uint32_t at = (uint32_t)a->code.len;
    a64_word(a, w);
    add_fixup_at(a, kind, rd, label, at);
}

static uint32_t read_word_at(A64Asm *a, uint32_t off) {
    uint32_t w;
    memcpy(&w, a->code.data + off, 4);
    return w;
}

static void write_word_at(A64Asm *a, uint32_t off, uint32_t w) {
    memcpy(a->code.data + off, &w, 4);
}

int a64_resolve(A64Asm *a) {
    int rc = 0;
    for (size_t i = 0; i < a->nfixups; i++) {
        A64Fixup *f = &a->fixups[i];
        if (!a->labels[f->label].bound) {
            fprintf(stderr, "fakecc: a64 label %d unbound\n", f->label);
            rc = -1;
            continue;
        }
        uint32_t tgt = a->labels[f->label].pos;
        uint32_t w = read_word_at(a, f->at);
        if (f->kind == A64_FIX_B26) {
            int64_t d = (int64_t)tgt - (int64_t)f->at;
            if ((d & 3) || d < -(1LL << 27) || d >= (1LL << 27)) {
                fprintf(stderr, "fakecc: a64 b/bl out of range\n");
                rc = -1;
                continue;
            }
            w |= (uint32_t)((d >> 2) & 0x3FFFFFFLL);
        } else if (f->kind == A64_FIX_B19) {
            int64_t d = (int64_t)tgt - (int64_t)f->at;
            if ((d & 3) || d < -(1LL << 20) || d >= (1LL << 20)) {
                fprintf(stderr,
                        "fakecc: a64 conditional branch out of range: "
                        "%lld bytes to its target, limit %d; the function "
                        "holding it emitted more code than %d bytes\n",
                        (long long)d, 1 << 20, 1 << 20);
                rc = -1;
                continue;
            }
            w |= (uint32_t)(((d >> 2) & 0x7FFFFLL) << 5);
        } else { /* A64_FIX_ADRP / A64_FIX_ADRP_ADD */
            int64_t pc = (int64_t)f->at + (int64_t)a->base_off;
            int64_t tv = (int64_t)tgt + (int64_t)a->base_off;
            int64_t pc_page = pc & ~(int64_t)0xFFF;
            int64_t t_page  = tv & ~(int64_t)0xFFF;
            int64_t pages = (t_page - pc_page) >> 12;
            if (pages < -(1LL << 20) || pages >= (1LL << 20)) {
                fprintf(stderr, "fakecc: a64 adrp out of range\n");
                rc = -1;
                continue;
            }
            w |= (uint32_t)((pages & 3) << 29);
            w |= (uint32_t)(((pages >> 2) & 0x7FFFFLL) << 5);
            write_word_at(a, f->at, w);
            if (f->kind == A64_FIX_ADRP_ADD) {
                /* Patch the following ADD (imm12, shift 0) with the target's
                 * in-page offset. */
                uint32_t aw = read_word_at(a, f->at + 4);
                aw |= (uint32_t)(((uint64_t)tv) & 0xFFFu) << 10;
                write_word_at(a, f->at + 4, aw);
            }
            continue;
        }
        write_word_at(a, f->at, w);
    }
    /* Fixups are one-shot; reset so a reused buffer stays clean. */
    a->nfixups = 0;
    return rc;
}

/* ================================================================== */
/* Field helpers                                                       */
/* ================================================================== */

#define RD(r)   ((r) & 31)
#define RN(r)   (((r) & 31) << 5)
#define RM(r)   (((r) & 31) << 16)

/* ================================================================== */
/* Moves / constants                                                   */
/* ================================================================== */

void a64_mov_reg(A64Asm *a, int rd, int rm, int is64) {
    /* ORR (shifted register), shift 0, Rn = ZR(31). */
    uint32_t base = is64 ? 0xAA0003E0u : 0x2A0003E0u;
    a64_word(a, base | RM(rm) | RD(rd));
}

void a64_movz(A64Asm *a, int rd, unsigned imm16, unsigned hw, int is64) {
    uint32_t base = is64 ? 0xD2800000u : 0x52800000u;
    a64_word(a, base | ((hw & 3) << 21) | ((imm16 & 0xFFFF) << 5) | RD(rd));
}

void a64_movk(A64Asm *a, int rd, unsigned imm16, unsigned hw, int is64) {
    uint32_t base = is64 ? 0xF2800000u : 0x72800000u;
    a64_word(a, base | ((hw & 3) << 21) | ((imm16 & 0xFFFF) << 5) | RD(rd));
}

void a64_movn(A64Asm *a, int rd, unsigned imm16, unsigned hw, int is64) {
    uint32_t base = is64 ? 0x92800000u : 0x12800000u;
    a64_word(a, base | ((hw & 3) << 21) | ((imm16 & 0xFFFF) << 5) | RD(rd));
}

void a64_mov_imm64(A64Asm *a, int rd, uint64_t v) {
    /* movz at the lowest non-zero halfword, movk for the remaining three. */
    int first = -1;
    for (int i = 0; i < 4; i++)
        if ((v >> (16 * i)) & 0xFFFF) { first = i; break; }
    if (first < 0) {
        a64_movz(a, rd, 0, 0, 1);
        return;
    }
    a64_movz(a, rd, (unsigned)((v >> (16 * first)) & 0xFFFF),
             (unsigned)first, 1);
    for (int i = first + 1; i < 4; i++) {
        unsigned h = (unsigned)((v >> (16 * i)) & 0xFFFF);
        if (h)
            a64_movk(a, rd, h, (unsigned)i, 1);
    }
}

/* ================================================================== */
/* Integer arithmetic                                                  */
/* ================================================================== */

static uint32_t addsub_imm_base(int is64, int is_sub, int setflags) {
    return (is64 ? 0x80000000u : 0)
         | (is_sub ? 0x40000000u : 0)
         | (setflags ? 0x20000000u : 0)
         | 0x11000000u;
}

void a64_add_imm12(A64Asm *a, int rd, int rn, unsigned imm12,
                   int shift12, int is64, int setflags) {
    uint32_t w = addsub_imm_base(is64, 0, setflags)
               | (shift12 ? (1u << 22) : 0)
               | ((imm12 & 0xFFF) << 10) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_sub_imm12(A64Asm *a, int rd, int rn, unsigned imm12,
                   int shift12, int is64, int setflags) {
    uint32_t w = addsub_imm_base(is64, 1, setflags)
               | (shift12 ? (1u << 22) : 0)
               | ((imm12 & 0xFFF) << 10) | RN(rn) | RD(rd);
    a64_word(a, w);
}

static uint32_t addsub_reg_base(int is64, int is_sub, int setflags) {
    return (is64 ? 0x80000000u : 0)
         | (is_sub ? 0x40000000u : 0)
         | (setflags ? 0x20000000u : 0)
         | 0x0B000000u;
}

void a64_add_reg(A64Asm *a, int rd, int rn, int rm,
                 int shift, unsigned amt, int is64, int setflags) {
    uint32_t w = addsub_reg_base(is64, 0, setflags)
               | ((shift & 3) << 22) | ((amt & 0x3F) << 10)
               | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_sub_reg(A64Asm *a, int rd, int rn, int rm,
                 int shift, unsigned amt, int is64, int setflags) {
    uint32_t w = addsub_reg_base(is64, 1, setflags)
               | ((shift & 3) << 22) | ((amt & 0x3F) << 10)
               | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_neg(A64Asm *a, int rd, int rm, int is64) {
    /* SUB Rd, ZR, Rm. */
    a64_sub_reg(a, rd, 31, rm, A64_LSL, 0, is64, 0);
}

/* Encode a logical bitmask immediate (ARM ARM EncodeBitMasks).
 * Returns 0 and fills N/immr/imms if v is representable, else -1. */
static int encode_limm(uint64_t v, int is64,
                       unsigned *out_n, unsigned *out_immr,
                       unsigned *out_imms) {
    int datasize = is64 ? 64 : 32;
    uint64_t vmask = is64 ? ~0ULL : 0xFFFFFFFFULL;
    v &= vmask;
    if (v == 0 || v == vmask) return -1;

    static const int esizes[6] = {64, 32, 16, 8, 4, 2};
    for (int len = 0; len < 6; len++) {
        int esize = esizes[len];
        if (esize > datasize) continue;
        uint64_t emask = esize == 64 ? ~0ULL : ((1ULL << esize) - 1);
        uint64_t pat = v & emask;
        uint64_t rep = 0;
        for (int e = 0; e < datasize / esize; e++)
            rep |= pat << (e * esize);
        rep &= vmask;
        if (rep != v) continue;
        /* Find a rotation that turns pat into a run of S+1 ones
         * (welem = 2^(S+1)-1).  The decoder applies ROR(welem, R), so
         * the field R is the complement of pat's own rotation. */
        for (int r = 0; r < esize; r++) {
            /* Rotate pat right by r within an esize-bit field.  Writing the
             * common form unconditionally is UB when esize is 64 and r is 0:
             * `pat << (esize - r)` shifts a uint64_t by 64, which UBSan
             * aborts on.  A rotation by zero is pat itself, and for r > 0
             * the shift distance is at most esize-1, so this is safe with
             * no change in what either branch computes. */
            uint64_t w = r == 0
                             ? (pat & emask)
                             : ((pat >> r) | (pat << (esize - r))) & emask;
            if (w == 0) continue;
            if ((w & (w + 1)) != 0) continue;
            /* w = (1 << k) - 1; S = k - 1. */
            int k = 0;
            while (k < esize && ((w >> k) & 1)) k++;
            if (k == 0 || k == esize) continue;
            int s = k - 1;
            unsigned prefix = (esize == 64)
                ? 0u
                : ((~((unsigned)(esize * 2) - 1u)) & 0x3Fu);
            *out_n = (esize == 64) ? 1u : 0u;
            *out_immr = (unsigned)((esize - r) % esize);
            *out_imms = prefix | (unsigned)s;
            return 0;
        }
    }
    return -1;
}

static void logical_imm(A64Asm *a, int opc, int rd, int rn,
                        uint64_t v, int is64, int *ok) {
    unsigned n, immr, imms;
    if (encode_limm(v, is64, &n, &immr, &imms) != 0) {
        if (ok) *ok = 0;
        return;
    }
    if (ok) *ok = 1;
    uint32_t w = (is64 ? 0x80000000u : 0)
               | ((opc & 3) << 29)
               | (0x24u << 23)             /* 100100 fixed field */
               | (n << 22) | (immr << 16) | (imms << 10)
               | RN(rn) | RD(rd);
    a64_word(a, w);
}

int a64_and_imm(A64Asm *a, int rd, int rn, uint64_t v, int is64) {
    int ok = 1;
    logical_imm(a, 0, rd, rn, v, is64, &ok);
    return ok ? 0 : -1;
}

int a64_ands_imm(A64Asm *a, int rd, int rn, uint64_t v, int is64) {
    int ok = 1;
    logical_imm(a, 3, rd, rn, v, is64, &ok);
    return ok ? 0 : -1;
}

int a64_or_imm(A64Asm *a, int rd, int rn, uint64_t v, int is64) {
    int ok = 1;
    logical_imm(a, 1, rd, rn, v, is64, &ok);
    return ok ? 0 : -1;
}

int a64_eor_imm(A64Asm *a, int rd, int rn, uint64_t v, int is64) {
    int ok = 1;
    logical_imm(a, 2, rd, rn, v, is64, &ok);
    return ok ? 0 : -1;
}

static uint32_t logical_reg_base(int is64, int opc) {
    return (is64 ? 0x80000000u : 0) | ((opc & 3) << 29) | 0x0A000000u;
}

static void logical_reg(A64Asm *a, int opc, int rd, int rn, int rm, int is64) {
    uint32_t w = logical_reg_base(is64, opc) | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_and_reg(A64Asm *a, int rd, int rn, int rm, int is64) {
    logical_reg(a, 0, rd, rn, rm, is64);
}
void a64_ands_reg(A64Asm *a, int rd, int rn, int rm, int is64) {
    logical_reg(a, 3, rd, rn, rm, is64);
}
void a64_tst_reg(A64Asm *a, int rn, int rm, int is64) {
    logical_reg(a, 3, 31, rn, rm, is64);
}
void a64_or_reg(A64Asm *a, int rd, int rn, int rm, int is64) {
    logical_reg(a, 1, rd, rn, rm, is64);
}
void a64_eor_reg(A64Asm *a, int rd, int rn, int rm, int is64) {
    logical_reg(a, 2, rd, rn, rm, is64);
}

/* UBFM/SBFM shift-amount aliases. */
static void bitfield(A64Asm *a, int is_signed, int rd, int rn,
                     unsigned immr, unsigned imms, int is64) {
    uint32_t base = (is64 ? (0x80000000u | 0x00400000u) : 0)   /* sf + N */
                  | (is_signed ? 0x13000000u : 0x53000000u);
    a64_word(a, base | (immr << 16) | (imms << 10) | RN(rn) | RD(rd));
}

void a64_lsl_imm(A64Asm *a, int rd, int rn, unsigned amt, int is64) {
    unsigned w = is64 ? 64 : 32;
    bitfield(a, 0, rd, rn, (w - amt) & (w - 1), w - 1 - amt, is64);
}

void a64_lsr_imm(A64Asm *a, int rd, int rn, unsigned amt, int is64) {
    /* LSR is UBFM with imms fixed to the top element bit. */
    unsigned w = is64 ? 64 : 32;
    bitfield(a, 0, rd, rn, amt, w - 1, is64);
}

void a64_asr_imm(A64Asm *a, int rd, int rn, unsigned amt, int is64) {
    unsigned w = is64 ? 64 : 32;
    bitfield(a, 1, rd, rn, amt, w - 1, is64);
}

void a64_mul(A64Asm *a, int rd, int rn, int rm, int is64) {
    /* MADD with Ra = ZR. */
    uint32_t w = (is64 ? 0x80000000u : 0) | 0x1B000000u
               | RM(rm) | (31u << 10) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_umulh(A64Asm *a, int rd, int rn, int rm) {
    /* High 64 bits of an unsigned 64x64 product. */
    a64_word(a, 0x9BC07C00u | RM(rm) | RN(rn) | RD(rd));
}

void a64_msub(A64Asm *a, int rd, int rn, int rm, int ra, int is64) {
    /* MSUB: MADD encoding with o0 = 1 at bit 15 (not 21). */
    uint32_t w = (is64 ? 0x80000000u : 0) | 0x1B000000u | (1u << 15)
               | RM(rm) | ((ra & 31) << 10) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_udiv(A64Asm *a, int rd, int rn, int rm, int is64) {
    uint32_t w = (is64 ? 0x80000000u : 0) | 0x1AC00800u
               | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_sdiv(A64Asm *a, int rd, int rn, int rm, int is64) {
    uint32_t w = (is64 ? 0x80000000u : 0) | 0x1AC00C00u
               | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

/* Variable shifts: the hardware masks the count to 0..63 / 0..31. */
static void var_shift(A64Asm *a, uint32_t base64, int rd, int rn, int rm,
                      int is64) {
    uint32_t w = (is64 ? base64 : base64 & ~0x80000000u)
               | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}
void a64_lslv(A64Asm *a, int rd, int rn, int rm, int is64) {
    var_shift(a, 0x9AC02000u, rd, rn, rm, is64);
}
void a64_lsrv(A64Asm *a, int rd, int rn, int rm, int is64) {
    var_shift(a, 0x9AC02400u, rd, rn, rm, is64);
}
void a64_asrv(A64Asm *a, int rd, int rn, int rm, int is64) {
    var_shift(a, 0x9AC02800u, rd, rn, rm, is64);
}
void a64_rorv(A64Asm *a, int rd, int rn, int rm, int is64) {
    var_shift(a, 0x9AC02C00u, rd, rn, rm, is64);
}

/* CSET: CSINC Xd, XZR, XZR, invert(cond); the inverse condition is
 * cond XOR 1 (e.g. LT↔GE), NOT a bitwise complement. */
void a64_cset(A64Asm *a, int rd, int cond, int is64) {
    uint32_t w = (is64 ? 0x9A9F07E0u : 0x1A9F07E0u)
               | (((unsigned)cond ^ 1u) << 12) | RD(rd);
    a64_word(a, w);
}

void a64_csel(A64Asm *a, int rd, int rn, int rm, int cond, int is64) {
    uint32_t w = (is64 ? 0x9A800000u : 0x1A800000u)
               | RM(rm) | ((unsigned)cond << 12) | RN(rn) | RD(rd);
    a64_word(a, w);
}

/* MVN: ORN Xd, XZR, Xm. */
void a64_mvn(A64Asm *a, int rd, int rm, int is64) {
    uint32_t w = (is64 ? 0xAA2003E0u : 0x2A2003E0u) | RM(rm) | RD(rd);
    a64_word(a, w);
}

/* Sign/zero-extending aliases over SBFM/UBFM. */
void a64_sxt(A64Asm *a, int rd, int rn, unsigned from_bytes, int is64) {
    /* sxtb (imms 7), sxth (15), sxtw (31, 64-bit destination only). */
    unsigned imms = from_bytes <= 1 ? 7u : from_bytes == 2 ? 15u : 31u;
    bitfield(a, 1, rd, rn, 0, imms, is64);
}
void a64_uxt(A64Asm *a, int rd, int rn, unsigned from_bytes, int is64) {
    unsigned imms = from_bytes <= 1 ? 7u : from_bytes == 2 ? 15u : 31u;
    bitfield(a, 0, rd, rn, 0, imms, is64);
}

/* ================================================================== */
/* Compare                                                             */
/* ================================================================== */

void a64_cmp_imm12(A64Asm *a, int rn, unsigned imm12, int shift12, int is64) {
    /* SUBS XZR, Rn, #imm. */
    uint32_t w = addsub_imm_base(is64, 1, 1)
               | (shift12 ? (1u << 22) : 0)
               | ((imm12 & 0xFFF) << 10) | RN(rn) | 31u;
    a64_word(a, w);
}

void a64_cmp_reg(A64Asm *a, int rn, int rm, int is64) {
    /* SUBS XZR, Rn, Rm. */
    uint32_t w = addsub_reg_base(is64, 1, 1) | RM(rm) | RN(rn) | 31u;
    a64_word(a, w);
}

/* ================================================================== */
/* Loads / stores — unsigned immediate offset                          */
/* ================================================================== */

static void ls_imm(A64Asm *a, uint32_t base, int rt, int rn,
                   int off, int scale) {
    if (off < 0 || (off & (scale - 1))) {
        fprintf(stderr, "fakecc: a64 bad load/store offset %d\n", off);
        exit(1);
    }
    unsigned pimm = (unsigned)(off / scale) & 0xFFF;
    a64_word(a, base | (pimm << 10) | RN(rn) | RD(rt));
}

/* Unscaled signed-offset pairs (LDUR/STUR): imm9 range -256..255.
 * Used for fp-relative locals below the frame pointer (A64's scaled
 * unsigned-offset forms cannot encode negative displacements). */
static void ls_unscaled(A64Asm *a, uint32_t base, int rt, int rn, int off) {
    if (off < -256 || off > 255) {
        fprintf(stderr, "fakecc: a64 unscaled offset %d out of imm9\n", off);
        exit(1);
    }
    uint32_t pimm = (uint32_t)(off & 0x1FF);
    a64_word(a, base | (pimm << 12) | RN(rn) | RD(rt));
}
void a64_stur64(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0xF8000000u, rt, rn, off); }
void a64_ldur64(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0xF8400000u, rt, rn, off); }
void a64_stur32(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0xB8000000u, rt, rn, off); }
void a64_ldur32(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0xB8400000u, rt, rn, off); }
void a64_stur16(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x78000000u, rt, rn, off); }
void a64_ldur16(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x78400000u, rt, rn, off); }
void a64_stur8 (A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x38000000u, rt, rn, off); }
void a64_ldur8 (A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x38400000u, rt, rn, off); }
void a64_ldursb64(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x38800000u, rt, rn, off); }
void a64_ldursh64(A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0x78800000u, rt, rn, off); }
void a64_ldursw  (A64Asm *a, int rt, int rn, int off) { ls_unscaled(a, 0xB8800000u, rt, rn, off); }

void a64_str64(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xF9000000u, rt, rn, off, 8); }
void a64_ldr64(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xF9400000u, rt, rn, off, 8); }
void a64_str32(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xB9000000u, rt, rn, off, 4); }
void a64_ldr32(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xB9400000u, rt, rn, off, 4); }
void a64_str16(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x79000000u, rt, rn, off, 2); }
void a64_ldr16(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x79400000u, rt, rn, off, 2); }
void a64_str8 (A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x39000000u, rt, rn, off, 1); }
void a64_ldr8 (A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x39400000u, rt, rn, off, 1); }
void a64_ldrsw  (A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xB9800000u, rt, rn, off, 4); }
void a64_ldrsb64(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x39800000u, rt, rn, off, 1); }
void a64_ldrsh64(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0x79800000u, rt, rn, off, 2); }

/* Pre/post-indexed single-register loads & stores: simm9 in -256..255. */
static void ls_indexed(A64Asm *a, uint32_t base, int rt, int rn,
                       int off, A64IndexMode mode) {
    if (off < -256 || off > 255 ||
        (mode != A64_IDX_POST && mode != A64_IDX_PRE)) {
        fprintf(stderr, "fakecc: a64 bad indexed offset %d / mode %d\n",
                off, (int)mode);
        exit(1);
    }
    uint32_t pimm = (uint32_t)(off & 0x1FF);
    a64_word(a, base | (pimm << 12) | ((uint32_t)mode << 10)
                     | RN(rn) | RD(rt));
}
void a64_str64_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xF8000000u, rt, rn, off, mode); }
void a64_ldr64_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xF8400000u, rt, rn, off, mode); }
void a64_str32_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xB8000000u, rt, rn, off, mode); }
void a64_ldr32_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xB8400000u, rt, rn, off, mode); }
void a64_str16_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x78000000u, rt, rn, off, mode); }
void a64_ldr16_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x78400000u, rt, rn, off, mode); }
void a64_str8_idx (A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x38000000u, rt, rn, off, mode); }
void a64_ldr8_idx (A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x38400000u, rt, rn, off, mode); }
void a64_ldrsw_idx  (A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xB8800000u, rt, rn, off, mode); }
void a64_ldrsb64_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x38800000u, rt, rn, off, mode); }
void a64_ldrsh64_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x78800000u, rt, rn, off, mode); }

/* ================================================================== */
/* Loads / stores — register offset                                    */
/* ================================================================== */

static void ls_reg(A64Asm *a, uint32_t base, int rt, int rn, int rm) {
    a64_word(a, base | RM(rm) | RN(rn) | RD(rt));
}

void a64_ldr64_reg(A64Asm *a, int rt, int rn, int rm) { ls_reg(a, 0xF8606800u, rt, rn, rm); }
void a64_str64_reg(A64Asm *a, int rt, int rn, int rm) { ls_reg(a, 0xF8206800u, rt, rn, rm); }
void a64_ldr16_reg(A64Asm *a, int rt, int rn, int rm) { ls_reg(a, 0x78606800u, rt, rn, rm); }
void a64_ldrsb64_reg(A64Asm *a, int rt, int rn, int rm) { ls_reg(a, 0x38A06800u, rt, rn, rm); }

/* ================================================================== */
/* Pair load/store                                                     */
/* ================================================================== */

/* Address-mode bits [25:23] relative to the signed-offset opcode:
 *   offset 010 (base as given), post-index 001, pre-index 011.
 * Pairs of 32-bit words share the same pattern with base 0x29x00000. */
static void pair_op(A64Asm *a, uint32_t base, int rt, int rt2,
                    int rn, int scaled_off, A64PairMode mode) {
    /* mode_adjust: OFFSET +0x00000000; POST clear bit24 set bit23;
     * PRE set bit23. */
    uint32_t w = base;
    if (mode == A64_PAIR_POST)
        w = (w & ~0x01000000u) | 0x00800000u;
    else if (mode == A64_PAIR_PRE)
        w |= 0x00800000u;
    w |= (uint32_t)((scaled_off & 0x7F) << 15);
    w |= ((rt2 & 31) << 10) | RN(rn) | RD(rt);
    a64_word(a, w);
}

void a64_stp64(A64Asm *a, int rt, int rt2, int rn, int off, A64PairMode mode) {
    pair_op(a, 0xA9000000u, rt, rt2, rn, off / 8, mode);
}
void a64_ldp64(A64Asm *a, int rt, int rt2, int rn, int off, A64PairMode mode) {
    pair_op(a, 0xA9400000u, rt, rt2, rn, off / 8, mode);
}
void a64_stp32(A64Asm *a, int rt, int rt2, int rn, int off, A64PairMode mode) {
    pair_op(a, 0x29000000u, rt, rt2, rn, off / 4, mode);
}
void a64_ldp32(A64Asm *a, int rt, int rt2, int rn, int off, A64PairMode mode) {
    pair_op(a, 0x29400000u, rt, rt2, rn, off / 4, mode);
}

/* ================================================================== */
/* Branches / system / page addressing                                 */
/* ================================================================== */

void a64_b(A64Asm *a, int label) {
    word_with_fixup(a, 0x14000000u, A64_FIX_B26, 0, label);
}

void a64_bl(A64Asm *a, int label) {
    word_with_fixup(a, 0x94000000u, A64_FIX_B26, 0, label);
}

/* Wide form of a conditional branch: invert the condition so that taking it
 * skips one instruction, then reach the real target with an unconditional
 * branch, whose ±128 MB range covers anything this compiler can emit.
 *
 *     b.<inv cond> over      taken => skip the b below (original: fall thru)
 *     b           target
 *   over:
 *
 * `over` is eight bytes past the inverted branch, so that one always fits in
 * the short form.  Costs one extra word per conditional branch, which is why
 * it is opt-in per function rather than the default.
 */
static void wide_branch_over(A64Asm *a, uint32_t inv_word, int label) {
    int over = a64_new_label(a);
    word_with_fixup(a, inv_word, A64_FIX_B19, 0, over);
    a64_b(a, label);
    a64_bind(a, over);
}

void a64_bcond(A64Asm *a, int cond, int label) {
    /* Inverting the condition is flipping its low bit: EQ<->NE, CS<->CC, ... */
    if (a->wide_cond)
        wide_branch_over(a, 0x54000000u | ((cond ^ 1) & 15), label);
    else
        word_with_fixup(a, 0x54000000u | (cond & 15), A64_FIX_B19, 0, label);
}

void a64_cbz(A64Asm *a, int rt, int label, int is64) {
    if (a->wide_cond)
        wide_branch_over(a, (is64 ? 0xB5000000u : 0x35000000u) | RD(rt), label);
    else
        word_with_fixup(a, (is64 ? 0xB4000000u : 0x34000000u) | RD(rt),
                        A64_FIX_B19, 0, label);
}

void a64_cbnz(A64Asm *a, int rt, int label, int is64) {
    if (a->wide_cond)
        wide_branch_over(a, (is64 ? 0xB4000000u : 0x34000000u) | RD(rt), label);
    else
        word_with_fixup(a, (is64 ? 0xB5000000u : 0x35000000u) | RD(rt),
                        A64_FIX_B19, 0, label);
}

void a64_ret(A64Asm *a, int rn) {
    a64_word(a, 0xD65F0000u | RN(rn));
}

void a64_svc(A64Asm *a, unsigned imm16) {
    a64_word(a, 0xD4000001u | ((imm16 & 0xFFFF) << 5));
}

void a64_adrp_label(A64Asm *a, int rd, int label) {
    word_with_fixup(a, 0x90000000u | RD(rd), A64_FIX_ADRP, rd, label);
}

/* ADRP + ADD pair resolving a label's runtime address into rd (PIE-safe;
 * the ADD low12 word is patched by a64_resolve). */
void a64_adrp_add_label(A64Asm *a, int rd, int label) {
    uint32_t at = (uint32_t)a->code.len;
    a64_word(a, 0x90000000u | RD(rd));                       /* adrp rd, page */
    a64_add_imm12(a, rd, rd, 0, 0, 1, 0);                    /* add rd,rd,#lo */
    add_fixup_at(a, A64_FIX_ADRP_ADD, rd, label, at);
}

/* Indirect branch / branch-with-link through a register. */
void a64_br_reg(A64Asm *a, int rn) {
    a64_word(a, 0xD61F0000u | RN(rn));
}
void a64_blr(A64Asm *a, int rn) {
    a64_word(a, 0xD63F0000u | RN(rn));
}

/* Pointer authentication.  These are HINT-space encodings -- the CPU treats
 * them as no-ops unless the process opted in at exec time -- so emitting them
 * unconditionally is safe and keeps the generated code the same shape the
 * rest of the system uses.
 *
 * The encodings below were read out of an assembled reference rather than
 * written down from the ARM manual: a plausible-looking guess here is worse
 * than no support, because a wrong word is either an illegal instruction or
 * an unrelated operation.  `ret` is in the same space (0xd65f0..00 is the
 * authenticated-return half of RET) and is already emitted as a plain ret,
 * which the hardware also accepts. */
void a64_paciasp(A64Asm *a) {
    a64_word(a, 0xD503233Fu);
}

void a64_pacia(A64Asm *a, int rt) {
    a64_word(a, 0xDAC10000u | RD(rt));
}

void a64_autda(A64Asm *a, int rt, int rn) {
    a64_word(a, 0xDAC10000u | RD(rt) | RN(rn));
}

void a64_retab(A64Asm *a) {
    a64_word(a, 0xD65F0FFFu);
}

/* ================================================================== */
/* Scalar floating point                                               */
/* ================================================================== */

void a64_fmov_reg(A64Asm *a, int rd, int rm, int is_double) {
    /* ORR Vd.16B, Vn.16B, Vm.16B: the source is placed in Rn with
     * Rm = ZERO (00000), which assembles/disassembles as FMOV Vd, Vn. */
    uint32_t base = is_double ? 0x1E604000u : 0x1E204000u;
    a64_word(a, base | RN(rm) | RD(rd));
}

void a64_fmov_gp(A64Asm *a, int rd, int rn, int to_vec, int is64) {
    /* FMOV (general), scalar.  Checked against clang -arch arm64:
     *   fmov x0, d0 = 9e660000    fmov d1, x1 = 9e670021
     *   fmov w2, s2 = 1e260042    fmov s3, w3 = 1e270063 */
    uint32_t base = is64
        ? (to_vec ? 0x9E670000u : 0x9E660000u)
        : (to_vec ? 0x1E270000u : 0x1E260000u);
    a64_word(a, base | RN(rn) | RD(rd));
}

static void fp_op(A64Asm *a, uint32_t base_d, uint32_t base_s,
                  int rd, int rn, int rm, int is_double) {
    uint32_t w = (is_double ? base_d : base_s) | RM(rm) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_fadd(A64Asm *a, int rd, int rn, int rm, int is_double) {
    fp_op(a, 0x1E602800u, 0x1E202800u, rd, rn, rm, is_double);
}
void a64_fsub(A64Asm *a, int rd, int rn, int rm, int is_double) {
    fp_op(a, 0x1E603800u, 0x1E203800u, rd, rn, rm, is_double);
}
void a64_fmul(A64Asm *a, int rd, int rn, int rm, int is_double) {
    fp_op(a, 0x1E600800u, 0x1E200800u, rd, rn, rm, is_double);
}
void a64_fdiv(A64Asm *a, int rd, int rn, int rm, int is_double) {
    fp_op(a, 0x1E601800u, 0x1E201800u, rd, rn, rm, is_double);
}
void a64_fsqrt(A64Asm *a, int rd, int rn, int is_double) {
    uint32_t w = (is_double ? 0x1E61C000u : 0x1E21C000u) | RN(rn) | RD(rd);
    a64_word(a, w);
}
void a64_fcmp(A64Asm *a, int rn, int rm, int is_double) {
    fp_op(a, 0x1E602000u, 0x1E202000u, 0, rn, rm, is_double);
}
void a64_scvtf(A64Asm *a, int rd, int rn, int from64) {
    /* D from X: 0x9E620000; S from W: 0x1E220000. */
    uint32_t w = (from64 ? 0x9E620000u : 0x1E220000u) | RN(rn) | RD(rd);
    a64_word(a, w);
}
void a64_fcvtzs(A64Asm *a, int rd, int rn, int to64) {
    /* X from D: 0x9E780000; W from S: 0x1E380000. */
    uint32_t w = (to64 ? 0x9E780000u : 0x1E380000u) | RN(rn) | RD(rd);
    a64_word(a, w);
}

void a64_str_d(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xFD000000u, rt, rn, off, 8); }
void a64_ldr_d(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xFD400000u, rt, rn, off, 8); }
void a64_str_s(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xBD000000u, rt, rn, off, 4); }
void a64_ldr_s(A64Asm *a, int rt, int rn, int off) { ls_imm(a, 0xBD400000u, rt, rn, off, 4); }
void a64_str_d_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xFC000000u, rt, rn, off, mode); }
void a64_ldr_d_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xFC400000u, rt, rn, off, mode); }
void a64_str_s_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xBC000000u, rt, rn, off, mode); }
void a64_ldr_s_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0xBC400000u, rt, rn, off, mode); }
void a64_str_q_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x3C800000u, rt, rn, off, mode); }
void a64_ldr_q_idx(A64Asm *a, int rt, int rn, int off, A64IndexMode mode) { ls_indexed(a, 0x3CC00000u, rt, rn, off, mode); }

/* ================================================================== */
/* Auto-increment / auto-decrement addressing pass (-fauto-inc-dec)    */
/*                                                                     */
/* General post-RA A64 machine-instruction pass aligned with GCC's     */
/* auto-inc-dec.cc:                                                    */
/*   - Exact per-function CFG construction from bound labels & fixups  */
/*   - Exact backward GP register liveness (conservative on unknown    */
/*     instructions / indirect branches / calls)                       */
/*   - Intra-BB pairing for all 5 GCC forms: PRE_INC, PRE_DEC,         */
/*     POST_INC, POST_DEC, and general PRE_MODIFY / POST_MODIFY        */
/*     (arbitrary simm9 in [-256, 255], plus pair LDP/STP imm7)        */
/*   - Handles both 2-op (add/sub Xn, Xn, #imm or reg-const) and       */
/*     3-op copy-back (add/sub Xtmp, Xn, #imm + mem + mov Xn, Xtmp     */
/*     when Xtmp is proven dead after the mov)                         */
/*   - Enforces all ARMv8-A constraints: Rt != Xn writeback hazard,    */
/*     adds/subs flag preservation, 64-bit-only base updates, SP       */
/*     16-byte alignment & adjacency, relocation/ADRP+ADD pinning.     */
/* ------------------------------------------------------------------ */
/* Range restriction for per-function label / fixup scans.             */
/*                                                                    */
/* Fixups are appended when their word is emitted, and deletions keep   */
/* relative order, so fixups[] is nondecreasing in `at`.  Bound labels  */
/* are kept in nondecreasing `pos` order in lab_order[].  A pass that   */
/* works on one function [fn_start, fn_end) can therefore binary-search  */
/* the entries that belong to it; scanning the whole module once per    */
/* function made these passes quadratic in the number of functions.     */
/* ------------------------------------------------------------------ */

static size_t a64_fixup_lb(const A64Asm *a, uint32_t key) {
    size_t lo = 0, hi = a->nfixups;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (a->fixups[mid].at < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* First entry of lab_order whose bound position is >= key. */
static size_t a64_labord_lb(const A64Asm *a, uint32_t key) {
    size_t lo = 0, hi = a->n_lab_order;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (a->labels[a->lab_order[mid]].pos < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* First entry of lab_order whose bound position is > key. */
static size_t a64_labord_ub(const A64Asm *a, uint32_t key) {
    size_t lo = 0, hi = a->n_lab_order;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (a->labels[a->lab_order[mid]].pos <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* ================================================================== */

typedef struct {
    uint32_t use_gp;   /* bit r (0..30) = Xr; bit 31 = SP (never XZR) */
    uint32_t def_gp;   /* bit r (0..30) = Xr; bit 31 = SP (never XZR) */
    uint8_t  is_branch;
    uint8_t  is_uncond_branch;
    uint8_t  is_ret;
    uint8_t  is_ind_br;
    uint8_t  is_barrier;
} A64InsnInfo;

static inline uint32_t gp_bit_zr(int r) {
    return (r >= 0 && r < 31) ? (1u << (unsigned)r) : 0u;
}

static inline uint32_t gp_bit_sp(int r) {
    return (r >= 0 && r <= 31) ? (1u << (unsigned)r) : 0u;
}

static A64InsnInfo a64_decode_info(uint32_t w) {
    A64InsnInfo info;
    memset(&info, 0, sizeof info);

    /* NOP */
    if (w == 0xD503201Fu)
        return info;

    /* Unconditional branch: B */
    if ((w & 0xFC000000u) == 0x14000000u) {
        info.is_branch = 1;
        info.is_uncond_branch = 1;
        return info;
    }
    /* Direct call: BL */
    if ((w & 0xFC000000u) == 0x94000000u) {
        info.is_barrier = 1;
        /* x0..x18 + SP potentially read; x0..x18 + x30 (LR) clobbered */
        info.use_gp = 0x8007FFFFu;
        info.def_gp = 0x4007FFFFu;
        return info;
    }
    /* Conditional branch: B.cond */
    if ((w & 0xFF000010u) == 0x54000000u) {
        info.is_branch = 1;
        return info;
    }
    /* CBZ / CBNZ / TBZ / TBNZ */
    if ((w & 0x7E000000u) == 0x34000000u ||
        (w & 0x7E000000u) == 0x36000000u) {
        info.is_branch = 1;
        info.use_gp = gp_bit_zr((int)(w & 31u));
        return info;
    }
    /* RET */
    if ((w & 0xFFFFFC1Fu) == 0xD65F0000u) {
        int rn = (int)((w >> 5) & 31u);
        info.is_ret = 1;
        info.use_gp = 0xFFF80003u | gp_bit_zr(rn);
        return info;
    }
    /* BR (indirect branch) */
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) {
        info.is_ind_br = 1;
        info.use_gp = 0xFFFFFFFFu;
        return info;
    }
    /* BLR (indirect call) */
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
        int rn = (int)((w >> 5) & 31u);
        info.is_barrier = 1;
        info.use_gp = 0x8007FFFFu | gp_bit_zr(rn);
        info.def_gp = 0x4007FFFFu;
        return info;
    }

    /* ADD / SUB immediate: [28:23] == 100010 */
    if ((w & 0x1F800000u) == 0x11000000u) {
        int s = (int)((w >> 29) & 1u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_sp(rn);
        info.def_gp = s ? gp_bit_zr(rd) : gp_bit_sp(rd);
        return info;
    }
    /* ADD / SUB shifted register: [28:24] == 01011, bit 21 == 0 */
    if ((w & 0x1F200000u) == 0x0B000000u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* ADD / SUB extended register: [28:24] == 01011, bit 21 == 1 */
    if ((w & 0x1F200000u) == 0x0B200000u) {
        int s = (int)((w >> 29) & 1u);
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_sp(rn) | gp_bit_zr(rm);
        info.def_gp = s ? gp_bit_zr(rd) : gp_bit_sp(rd);
        return info;
    }
    /* MOVN / MOVZ / MOVK: [28:23] == 100101 */
    if ((w & 0x1F800000u) == 0x12800000u) {
        int opc = (int)((w >> 29) & 3u);
        int rd = (int)(w & 31u);
        info.def_gp = gp_bit_zr(rd);
        if (opc == 3) info.use_gp = gp_bit_zr(rd); /* MOVK reads old rd */
        return info;
    }
    /* Logical immediate: [28:23] == 100100 */
    if ((w & 0x1F800000u) == 0x12000000u) {
        int opc = (int)((w >> 29) & 3u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn);
        info.def_gp = (opc == 3) ? gp_bit_zr(rd) : gp_bit_sp(rd);
        return info;
    }
    /* Logical shifted register: [28:24] == 01010 */
    if ((w & 0x1F000000u) == 0x0A000000u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Bitfield (SBFM/BFM/UBFM): [28:23] == 100110 */
    if ((w & 0x1F800000u) == 0x13000000u) {
        int opc = (int)((w >> 29) & 3u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | (opc == 1 ? gp_bit_zr(rd) : 0u);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Extract (EXTR): [28:23] == 100111 */
    if ((w & 0x1F800000u) == 0x13800000u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* ADR / ADRP: [28:24] == 10000 */
    if ((w & 0x1F000000u) == 0x10000000u) {
        int rd = (int)(w & 31u);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Conditional select (CSEL/CSINC/CSINV/CSNEG): [28:21] == 11010100 */
    if ((w & 0x1FE00000u) == 0x1A800000u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Data-processing 2-source (UDIV/SDIV/LSLV/LSRV/ASRV/RORV) */
    if ((w & 0x5FE00000u) == 0x1AC00000u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Data-processing 1-source (RBIT/REV/CLZ/CLS) */
    if ((w & 0x5FE00000u) == 0x5AC00000u) {
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Data-processing 3-source (MADD/MSUB/MUL/SMADDL/UMADDL/SMULH/UMULH) */
    if ((w & 0x1F000000u) == 0x1B000000u) {
        int rm = (int)((w >> 16) & 31u);
        int ra = (int)((w >> 10) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        info.use_gp = gp_bit_zr(rn) | gp_bit_zr(rm) | gp_bit_zr(ra);
        info.def_gp = gp_bit_zr(rd);
        return info;
    }
    /* Single-register Load/Store (unsigned imm): [29:27]=111, [25:24]=01 */
    if ((w & 0x3B000000u) == 0x39000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        int rn   = (int)((w >> 5) & 31u);
        int rt   = (int)(w & 31u);
        int is_prfm = (!v && size == 3 && opc == 2);
        info.use_gp = gp_bit_sp(rn);
        if (!v && !is_prfm) {
            if (opc == 0) info.use_gp |= gp_bit_zr(rt);
            else          info.def_gp |= gp_bit_zr(rt);
        }
        return info;
    }
    /* Single-register Load/Store (unscaled / post / pre):
     * [29:27]=111, [25:24]=00, bit 21=0 */
    if ((w & 0x3B200000u) == 0x38000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        int mode = (int)((w >> 10) & 3u);
        int rn   = (int)((w >> 5) & 31u);
        int rt   = (int)(w & 31u);
        int is_prfm = (!v && size == 3 && opc == 2);
        info.use_gp = gp_bit_sp(rn);
        if (mode == 1 || mode == 3)
            info.def_gp |= gp_bit_sp(rn);
        if (!v && !is_prfm) {
            if (opc == 0) info.use_gp |= gp_bit_zr(rt);
            else          info.def_gp |= gp_bit_zr(rt);
        }
        return info;
    }
    /* Single-register Load/Store (register offset):
     * [29:27]=111, [25:24]=00, bit 21=1, [11:10]=10 */
    if ((w & 0x3B200C00u) == 0x38200800u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        int rm   = (int)((w >> 16) & 31u);
        int rn   = (int)((w >> 5) & 31u);
        int rt   = (int)(w & 31u);
        int is_prfm = (!v && size == 3 && opc == 2);
        info.use_gp = gp_bit_sp(rn) | gp_bit_zr(rm);
        if (!v && !is_prfm) {
            if (opc == 0) info.use_gp |= gp_bit_zr(rt);
            else          info.def_gp |= gp_bit_zr(rt);
        }
        return info;
    }
    /* Pair Load/Store (LDP/STP/LDNP/STNP): [29:27]=101 */
    if ((w & 0x3A000000u) == 0x28000000u) {
        int v     = (int)((w >> 26) & 1u);
        int amode = (int)((w >> 23) & 7u);
        int lbit  = (int)((w >> 22) & 1u);
        int rt2   = (int)((w >> 10) & 31u);
        int rn    = (int)((w >> 5) & 31u);
        int rt    = (int)(w & 31u);
        info.use_gp = gp_bit_sp(rn);
        if (amode == 1 || amode == 3)
            info.def_gp |= gp_bit_sp(rn);
        if (!v) {
            if (lbit) info.def_gp |= gp_bit_zr(rt) | gp_bit_zr(rt2);
            else      info.use_gp |= gp_bit_zr(rt) | gp_bit_zr(rt2);
        }
        return info;
    }
    /* Scalar FP 2-source (FADD/FSUB/FMUL/FDIV), 1-source (FMOV/FABS/FNEG/FCVT),
     * and FP compare (FCMP): no GP registers touched. */
    if ((w & 0x5F200C00u) == 0x1E200800u ||
        (w & 0x5F207C00u) == 0x1E204000u ||
        (w & 0x5F203C00u) == 0x1E202000u) {
        return info;
    }
    /* Scalar FP <-> GP conversion & FMOV (general): [28:24]=11110, bit21=1, [15:10]=0 */
    if ((w & 0x5F20FC00u) == 0x1E200000u) {
        int opcode = (int)((w >> 16) & 7u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        if (opcode == 2 || opcode == 3 || opcode == 7)
            info.use_gp = gp_bit_zr(rn);   /* SCVTF/UCVTF/FMOV Vd, Xn */
        else
            info.def_gp = gp_bit_zr(rd);   /* FCVTZS/FCVTZU/FMOV Xd, Vn */
        return info;
    }

    /* Conservative fallback: unrecognized instruction acts as full barrier. */
    info.use_gp = 0xFFFFFFFFu;
    info.def_gp = 0xFFFFFFFFu;
    info.is_barrier = 1;
    return info;
}

typedef struct {
    int is_pair;     /* 0 = single-reg LDR/STR/LDUR/STUR, 1 = LDP/STP */
    int is_gp;       /* 1 = GP register file (V==0), 0 = SIMD/FP (V==1) */
    int is_load;     /* 1 = load, 0 = store */
    int rn;          /* base register 0..31 */
    int rt;          /* primary target/source reg 0..31 */
    int rt2;         /* pair second reg 0..31 (-1 if single) */
    int disp;        /* signed byte displacement */
    int scale;       /* 1 for single-reg, 4/8/16 for pair */
    int min_delta;   /* -256 for single, -64*scale for pair */
    int max_delta;   /* 255 for single, 63*scale for pair */
} A64MemCand;

static int a64_parse_mem_cand(uint32_t w, A64MemCand *out) {
    memset(out, 0, sizeof *out);
    out->rt2 = -1;

    /* Single-register unsigned-immediate load/store: [29:27]=111, [25:24]=01 */
    if ((w & 0x3B000000u) == 0x39000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        int imm12 = (int)((w >> 10) & 0xFFFu);
        if (!v && size == 3 && opc >= 2) return 0; /* PRFM / reserved */
        if (!v && size == 2 && opc == 3) return 0; /* reserved */
        if (v && size != 0 && (opc & 2)) return 0; /* reserved */
        int scale = (v && size == 0 && (opc & 2)) ? 16 : (1 << size);
        out->is_pair   = 0;
        out->is_gp     = !v;
        out->is_load   = v ? (opc & 1) : (opc != 0);
        out->rn        = (int)((w >> 5) & 31u);
        out->rt        = (int)(w & 31u);
        out->disp      = imm12 * scale;
        out->scale     = 1;
        out->min_delta = -256;
        out->max_delta = 255;
        return 1;
    }
    /* Single-register unscaled load/store (LDUR/STUR):
     * [29:27]=111, [25:24]=00, bit21=0, [11:10]=00 */
    if ((w & 0x3B200C00u) == 0x38000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        int imm9 = (int)((w >> 12) & 0x1FFu);
        if (imm9 >= 256) imm9 -= 512;
        if (!v && size == 3 && opc >= 2) return 0;
        if (!v && size == 2 && opc == 3) return 0;
        if (v && size != 0 && (opc & 2)) return 0;
        out->is_pair   = 0;
        out->is_gp     = !v;
        out->is_load   = v ? (opc & 1) : (opc != 0);
        out->rn        = (int)((w >> 5) & 31u);
        out->rt        = (int)(w & 31u);
        out->disp      = imm9;
        out->scale     = 1;
        out->min_delta = -256;
        out->max_delta = 255;
        return 1;
    }
    /* Pair signed-offset load/store (LDP/STP):
     * [29:27]=101, [25:23]=010 (both GP V=0 and SIMD V=1) */
    if ((w & 0x3B800000u) == 0x29000000u) {
        int opc  = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int lbit = (int)((w >> 22) & 1u);
        int scale;
        if (!v) {
            if (opc == 0) scale = 4;
            else if (opc == 1 && lbit) scale = 4; /* LDPSW */
            else if (opc == 2) scale = 8;
            else return 0;
        } else {
            if (opc == 0) scale = 4;       /* S */
            else if (opc == 1) scale = 8;  /* D */
            else if (opc == 2) scale = 16; /* Q */
            else return 0;
        }
        int imm7 = (int)((w >> 15) & 0x7Fu);
        if (imm7 >= 64) imm7 -= 128;
        out->is_pair   = 1;
        out->is_gp     = !v;
        out->is_load   = lbit;
        out->rn        = (int)((w >> 5) & 31u);
        out->rt        = (int)(w & 31u);
        out->rt2       = (int)((w >> 10) & 31u);
        out->disp      = imm7 * scale;
        out->scale     = scale;
        out->min_delta = -64 * scale;
        out->max_delta = 63 * scale;
        return 1;
    }
    return 0;
}

static uint32_t a64_rewrite_mem_wb(uint32_t w, const A64MemCand *mc,
                                   int new_rn, int delta, int is_pre) {
    if (!mc->is_pair) {
        uint32_t mode = is_pre ? 3u : 1u;
        return (w & 0xFEC00000u)
             | ((uint32_t)(delta & 0x1FF) << 12)
             | (mode << 10)
             | ((uint32_t)(new_rn & 31) << 5)
             | (uint32_t)(mc->rt & 31);
    } else {
        int scaled = delta / mc->scale;
        return (w & 0xFE407C1Fu)
             | (is_pre ? 0x01800000u : 0x00800000u)
             | ((uint32_t)(scaled & 0x7F) << 15)
             | ((uint32_t)(new_rn & 31) << 5);
    }
}

typedef struct {
    int rd;
    int rn;
    int delta;
    int const_def_idx; /* >= 0 if delta came from a MOVZ/MOVN reg at this idx */
    int const_reg;     /* reg holding the constant if const_def_idx >= 0 */
} A64IncCand;

/* Check if word w is a 64-bit non-flag-setting ADD/SUB immediate or
 * ADD/SUB register with a known intra-BB constant operand. */
static int a64_parse_inc_cand(uint32_t w,
                              const int *has_const, const int64_t *const_val,
                              const int *const_def, A64IncCand *out) {
    memset(out, 0, sizeof *out);
    out->const_def_idx = -1;
    out->const_reg = -1;

    /* 64-bit ADD/SUB immediate, S=0, shift12=0:
     * sf=1, S=0, [28:23]=100010 -> (w & 0xBF800000u) == 0x91000000u */
    if ((w & 0xBF800000u) == 0x91000000u) {
        int op      = (int)((w >> 30) & 1u);
        int shift12 = (int)((w >> 22) & 1u);
        int imm12   = (int)((w >> 10) & 0xFFFu);
        if (shift12 || imm12 == 0) return 0;
        out->rd    = (int)(w & 31u);
        out->rn    = (int)((w >> 5) & 31u);
        out->delta = op ? -imm12 : imm12;
        return 1;
    }

    /* 64-bit ADD/SUB shifted-reg, S=0, shift=0, amt=0:
     * (w & 0xBFE0FC00u) == 0x8B000000u */
    if ((w & 0xBFE0FC00u) == 0x8B000000u) {
        int op = (int)((w >> 30) & 1u);
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        int rd = (int)(w & 31u);
        if (rd == 31 || rn == 31 || rm == 31) return 0;
        if (has_const[rm] && const_val[rm] != 0 &&
            const_val[rm] >= -1024 && const_val[rm] <= 1024) {
            int d = (int)const_val[rm];
            out->rd = rd;
            out->rn = rn;
            out->delta = op ? -d : d;
            out->const_def_idx = const_def[rm];
            out->const_reg = rm;
            return 1;
        }
        /* Commutative ADD: base in rm, constant in rn */
        if (!op && has_const[rn] && const_val[rn] != 0 &&
            const_val[rn] >= -1024 && const_val[rn] <= 1024) {
            out->rd = rd;
            out->rn = rm;
            out->delta = (int)const_val[rn];
            out->const_def_idx = const_def[rn];
            out->const_reg = rn;
            return 1;
        }
    }
    return 0;
}

/* True if 64-bit MOV rd, rm (ORR Xd, XZR, Xm), with rd < 31 and rm < 31. */
static int a64_parse_mov64(uint32_t w, int *rd_out, int *rm_out) {
    if ((w & 0xFFE0FFE0u) == 0xAA0003E0u) {
        int rd = (int)(w & 31u);
        int rm = (int)((w >> 16) & 31u);
        if (rd < 31 && rm < 31) {
            *rd_out = rd;
            *rm_out = rm;
            return 1;
        }
    }
    return 0;
}

/* Check if GP register reg (0..30) is live at instruction from_idx
 * within basic block [bb_start, bb_end), given live_out at bb_end. */
static int a64_reg_live_from(int reg, size_t from_idx, size_t bb_end,
                             const uint32_t *words, const uint8_t *deleted,
                             uint32_t live_out) {
    uint32_t bit = 1u << (unsigned)reg;
    for (size_t k = from_idx; k < bb_end; k++) {
        if (deleted[k]) continue;
        A64InsnInfo inf = a64_decode_info(words[k]);
        if (inf.use_gp & bit) return 1;
        if (inf.def_gp & bit) return 0;
    }
    return (live_out & bit) != 0;
}

/* Check if mem candidate mc can legally use writeback with base
 * and signed displacement delta (ARMv8-A architectural rules). */
static int a64_wb_legal(const A64MemCand *mc, int base, int delta) {
    if (delta == 0) return 0;
    if (delta < mc->min_delta || delta > mc->max_delta) return 0;
    if (mc->scale > 1 && (delta % mc->scale) != 0) return 0;
    /* ARMv8-A CONSTRAINED UNPREDICTABLE: writeback with Rt == Rn (or Rt2 == Rn)
     * when Rn != 31 (GP register file only; SIMD Vt is disjoint from GP Xn). */
    if (mc->is_gp && base != 31) {
        if (mc->rt == base) return 0;
        if (mc->is_pair && mc->rt2 == base) return 0;
    }
    /* SP (reg 31) must remain 16-byte aligned. */
    if (base == 31 && (delta & 15) != 0) return 0;
    return 1;
}

/* Check that no non-deleted instruction strictly between lo and hi touches
 * any register in reg_mask or acts as a barrier/call. */
static int a64_range_clean(size_t lo, size_t hi, uint32_t reg_mask,
                           const uint32_t *words, const uint8_t *deleted) {
    for (size_t k = lo + 1; k < hi; k++) {
        if (deleted[k]) continue;
        A64InsnInfo inf = a64_decode_info(words[k]);
        if (inf.is_barrier || inf.is_branch || inf.is_ret || inf.is_ind_br)
            return 0;
        if ((inf.use_gp & reg_mask) || (inf.def_gp & reg_mask))
            return 0;
    }
    return 1;
}

/* True if there are no non-deleted instructions strictly between lo and hi. */
static int a64_range_adjacent(size_t lo, size_t hi, const uint8_t *deleted) {
    for (size_t k = lo + 1; k < hi; k++)
        if (!deleted[k]) return 0;
    return 1;
}

int a64_auto_inc_dec(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                     const uint32_t *pinned_offs, size_t npinned,
                     uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) ||
        fn_end > a->code.len) {
        if (out_remap && fn_end >= fn_start && !((fn_end - fn_start) & 3u)) {
            size_t nw = (fn_end - fn_start) / 4u;
            for (size_t i = 0; i <= nw; i++)
                out_remap[i] = fn_start + (uint32_t)(i * 4u);
        }
        return 0;
    }

    size_t nwords = (fn_end - fn_start) / 4u;
    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    memcpy(words, a->code.data + fn_start, nwords * 4u);

    uint8_t *pinned  = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    uint8_t *leader  = xmalloc(nwords);
    memset(pinned,  0, nwords);
    memset(deleted, 0, nwords);
    memset(leader,  0, nwords);

    /* Pin fixup words (including the +4 ADD of ADRP+ADD) and caller-pinned
     * offsets (global page relocs, external calls). */
    size_t fx_lo = a64_fixup_lb(a, fn_start), fx_hi = a64_fixup_lb(a, fn_end);
    for (size_t i = fx_lo; i < fx_hi; i++) {
        uint32_t at = a->fixups[i].at;
        if (at >= fn_start && at < fn_end) {
            size_t wi = (at - fn_start) / 4u;
            pinned[wi] = 1;
            if (a->fixups[i].kind == A64_FIX_ADRP_ADD && wi + 1 < nwords)
                pinned[wi + 1] = 1;
        }
    }
    for (size_t i = 0; i < npinned; i++) {
        uint32_t at = pinned_offs[i];
        if (at >= fn_start && at < fn_end)
            pinned[(at - fn_start) / 4u] = 1;
    }

    /* Basic-block leaders: entry, bound label targets, post-branch words. */
    leader[0] = 1;
    size_t lo_lo = a64_labord_lb(a, fn_start), lo_hi = a64_labord_lb(a, fn_end);
    for (size_t oi = lo_lo; oi < lo_hi; oi++) {
        size_t i = (size_t)a->lab_order[oi];
        if (!a->labels[i].bound) continue;
        uint32_t pos = a->labels[i].pos;
        if (pos >= fn_start && pos < fn_end)
            leader[(pos - fn_start) / 4u] = 1;
    }
    for (size_t i = 0; i < nwords; i++) {
        A64InsnInfo inf = a64_decode_info(words[i]);
        if ((inf.is_branch || inf.is_ret || inf.is_ind_br) && i + 1 < nwords)
            leader[i + 1] = 1;
    }

    /* Partition into basic blocks [bb_start[b], bb_end[b]). */
    size_t nbb = 0;
    for (size_t i = 0; i < nwords; i++)
        if (leader[i]) nbb++;

    size_t *bb_start = xmalloc(nbb * sizeof(size_t));
    size_t *bb_end   = xmalloc(nbb * sizeof(size_t));
    int    *word_bb  = xmalloc(nwords * sizeof(int));
    {
        size_t b = 0;
        for (size_t i = 0; i < nwords; i++) {
            if (leader[i]) {
                if (b > 0) bb_end[b - 1] = i;
                bb_start[b++] = i;
            }
            word_bb[i] = (int)(b - 1);
        }
        bb_end[nbb - 1] = nwords;
    }

    /* Map branch fixup word index -> target basic block index. */
    int *br_target_bb = xmalloc(nwords * sizeof(int));
    for (size_t i = 0; i < nwords; i++) br_target_bb[i] = -1;
    size_t fx2_lo = a64_fixup_lb(a, fn_start), fx2_hi = a64_fixup_lb(a, fn_end);
    for (size_t i = fx2_lo; i < fx2_hi; i++) {
        A64Fixup *f = &a->fixups[i];
        if (f->kind != A64_FIX_B26 && f->kind != A64_FIX_B19) continue;
        if (f->at < fn_start || f->at >= fn_end) continue;
        if (f->label < 0 || (size_t)f->label >= a->nlabels ||
            !a->labels[f->label].bound)
            continue;
        uint32_t tgt = a->labels[f->label].pos;
        if (tgt >= fn_start && tgt < fn_end)
            br_target_bb[(f->at - fn_start) / 4u] = word_bb[(tgt - fn_start) / 4u];
    }

    /* Compute per-BB use/def summaries and iterative backward GP liveness. */
    uint32_t *bb_use      = xmalloc(nbb * sizeof(uint32_t));
    uint32_t *bb_def      = xmalloc(nbb * sizeof(uint32_t));
    uint32_t *bb_live_in  = xmalloc(nbb * sizeof(uint32_t));
    uint32_t *bb_live_out = xmalloc(nbb * sizeof(uint32_t));
    int      *bb_succ0    = xmalloc(nbb * sizeof(int));
    int      *bb_succ1    = xmalloc(nbb * sizeof(int));
    uint32_t *bb_exit_live = xmalloc(nbb * sizeof(uint32_t));

    for (size_t b = 0; b < nbb; b++) {
        uint32_t use = 0, def = 0;
        for (size_t i = bb_start[b]; i < bb_end[b]; i++) {
            A64InsnInfo inf = a64_decode_info(words[i]);
            use |= inf.use_gp & ~def;
            def |= inf.def_gp;
        }
        bb_use[b] = use;
        bb_def[b] = def;
        bb_live_in[b] = use;
        bb_live_out[b] = 0;
        bb_succ0[b] = -1;
        bb_succ1[b] = -1;
        bb_exit_live[b] = 0;

        size_t last = bb_end[b] - 1;
        A64InsnInfo linf = a64_decode_info(words[last]);
        if (linf.is_ret) {
            bb_exit_live[b] = 0xFFF80003u;
        } else if (linf.is_ind_br) {
            bb_exit_live[b] = 0xFFFFFFFFu;
        } else if (linf.is_uncond_branch) {
            if (br_target_bb[last] >= 0) bb_succ0[b] = br_target_bb[last];
            else bb_exit_live[b] = 0xFFFFFFFFu;
        } else if (linf.is_branch) {
            if (b + 1 < nbb) bb_succ0[b] = (int)(b + 1);
            else bb_exit_live[b] = 0xFFFFFFFFu;
            if (br_target_bb[last] >= 0) bb_succ1[b] = br_target_bb[last];
            else bb_exit_live[b] = 0xFFFFFFFFu;
        } else {
            if (b + 1 < nbb) bb_succ0[b] = (int)(b + 1);
            else bb_exit_live[b] = 0xFFFFFFFFu;
        }
    }

    for (;;) {
        int changed = 0;
        for (size_t bi = nbb; bi > 0; bi--) {
            size_t b = bi - 1;
            uint32_t out = bb_exit_live[b];
            if (bb_succ0[b] >= 0) out |= bb_live_in[bb_succ0[b]];
            if (bb_succ1[b] >= 0) out |= bb_live_in[bb_succ1[b]];
            uint32_t in = bb_use[b] | (out & ~bb_def[b]);
            if (out != bb_live_out[b] || in != bb_live_in[b]) {
                bb_live_out[b] = out;
                bb_live_in[b] = in;
                changed = 1;
            }
        }
        if (!changed) break;
    }

    /* Per-BB auto-inc-dec matching loop. */
    int merges = 0;
    for (size_t b = 0; b < nbb; b++) {
        size_t bs = bb_start[b], be = bb_end[b];
        int bb_changed = 1;
        while (bb_changed) {
            bb_changed = 0;

            /* Track known intra-BB constant registers (from MOVZ/MOVN). */
            int has_const[32];
            int64_t const_val[32];
            int const_def[32];
            memset(has_const, 0, sizeof has_const);
            for (int r = 0; r < 32; r++) const_def[r] = -1;

            for (size_t i = bs; i < be && !bb_changed; i++) {
                if (deleted[i]) continue;
                uint32_t wi = words[i];
                A64InsnInfo inf = a64_decode_info(wi);

                /* Try to treat i as an inc candidate (if not pinned). */
                A64IncCand inc;
                if (!pinned[i] &&
                    a64_parse_inc_cand(wi, has_const, const_val, const_def, &inc)) {

                    /* ---- Mode 1: In-place inc (inc.rd == inc.rn) ---- */
                    if (inc.rd == inc.rn) {
                        int base = inc.rn;
                        int delta = inc.delta;
                        uint32_t bmask = 1u << (unsigned)base;
                        int found = 0;

                        /* 1a: Look FORWARD for mem at j > i:
                         *   disp == 0      -> PRE  [base, #delta]!
                         *   disp == -delta -> POST [base], #delta */
                        for (size_t j = i + 1; j < be && !found; j++) {
                            if (deleted[j]) continue;
                            if (!pinned[j]) {
                                A64MemCand mc;
                                if (a64_parse_mem_cand(words[j], &mc) &&
                                    mc.rn == base &&
                                    (mc.disp == 0 || mc.disp == -delta) &&
                                    a64_wb_legal(&mc, base, delta) &&
                                    (base != 31 || a64_range_adjacent(i, j, deleted)) &&
                                    a64_range_clean(i, j, bmask, words, deleted)) {
                                    int is_pre = (mc.disp == 0);
                                    words[j] = a64_rewrite_mem_wb(words[j], &mc,
                                                                  base, delta, is_pre);
                                    deleted[i] = 1;
                                    if (inc.const_def_idx >= 0 &&
                                        !pinned[inc.const_def_idx] &&
                                        !a64_reg_live_from(inc.const_reg,
                                                           (size_t)inc.const_def_idx + 1,
                                                           be, words, deleted,
                                                           bb_live_out[b])) {
                                        deleted[inc.const_def_idx] = 1;
                                    }
                                    merges++;
                                    found = 1;
                                    bb_changed = 1;
                                    break;
                                }
                            }
                            A64InsnInfo jinf = a64_decode_info(words[j]);
                            if (jinf.is_barrier || jinf.is_branch ||
                                jinf.is_ret || jinf.is_ind_br ||
                                (jinf.use_gp & bmask) || (jinf.def_gp & bmask))
                                break;
                        }

                        /* 1b: Look BACKWARD for mem at j < i:
                         *   disp == 0     -> POST [base], #delta
                         *   disp == delta -> PRE  [base, #delta]! */
                        for (size_t jj = i; jj > bs && !found; jj--) {
                            size_t j = jj - 1;
                            if (deleted[j]) continue;
                            if (!pinned[j]) {
                                A64MemCand mc;
                                if (a64_parse_mem_cand(words[j], &mc) &&
                                    mc.rn == base &&
                                    (mc.disp == 0 || mc.disp == delta) &&
                                    a64_wb_legal(&mc, base, delta) &&
                                    (base != 31 || a64_range_adjacent(j, i, deleted)) &&
                                    a64_range_clean(j, i, bmask, words, deleted)) {
                                    int is_pre = (mc.disp == delta);
                                    words[j] = a64_rewrite_mem_wb(words[j], &mc,
                                                                  base, delta, is_pre);
                                    deleted[i] = 1;
                                    if (inc.const_def_idx >= 0 &&
                                        !pinned[inc.const_def_idx] &&
                                        !a64_reg_live_from(inc.const_reg,
                                                           (size_t)inc.const_def_idx + 1,
                                                           be, words, deleted,
                                                           bb_live_out[b])) {
                                        deleted[inc.const_def_idx] = 1;
                                    }
                                    merges++;
                                    found = 1;
                                    bb_changed = 1;
                                    break;
                                }
                            }
                            A64InsnInfo jinf = a64_decode_info(words[j]);
                            if (jinf.is_barrier || jinf.is_branch ||
                                jinf.is_ret || jinf.is_ind_br ||
                                (jinf.use_gp & bmask) || (jinf.def_gp & bmask))
                                break;
                        }
                    }

                    /* ---- Mode 2: 3-op inc (tmp = base + delta) + mem + mov base, tmp ---- */
                    else if (inc.rd < 31 && inc.rn < 31) {
                        int base = inc.rn;
                        int tmp  = inc.rd;
                        int delta = inc.delta;
                        uint32_t bmask = 1u << (unsigned)base;
                        uint32_t tmask = 1u << (unsigned)tmp;

                        /* Find a matching mov base, tmp at m > i in the same BB
                         * after which tmp is dead. */
                        size_t mov_idx = be;
                        for (size_t m = i + 1; m < be; m++) {
                            if (deleted[m]) continue;
                            int mrd = -1, mrm = -1;
                            if (!pinned[m] && a64_parse_mov64(words[m], &mrd, &mrm) &&
                                mrd == base && mrm == tmp) {
                                if (!a64_reg_live_from(tmp, m + 1, be, words, deleted,
                                                       bb_live_out[b])) {
                                    mov_idx = m;
                                }
                                break;
                            }
                            A64InsnInfo minf = a64_decode_info(words[m]);
                            if (minf.is_barrier || minf.is_branch ||
                                minf.is_ret || minf.is_ind_br)
                                break;
                            if ((minf.use_gp & bmask) || (minf.def_gp & bmask))
                                break;
                            if (minf.def_gp & tmask)
                                break;
                        }

                        if (mov_idx < be) {
                            int found = 0;

                            /* 2a: PRE/POST via mem at j in (i, mov_idx) using [tmp] */
                            for (size_t j = i + 1; j < mov_idx && !found; j++) {
                                if (deleted[j] || pinned[j]) continue;
                                A64MemCand mc;
                                if (a64_parse_mem_cand(words[j], &mc) &&
                                    mc.rn == tmp &&
                                    (mc.disp == 0 || mc.disp == -delta) &&
                                    a64_wb_legal(&mc, base, delta) &&
                                    !(mc.is_gp && (mc.rt == tmp || (mc.is_pair && mc.rt2 == tmp))) &&
                                    a64_range_clean(i, j, bmask | tmask, words, deleted) &&
                                    a64_range_clean(j, mov_idx, bmask | tmask, words, deleted)) {
                                    int is_pre = (mc.disp == 0);
                                    words[j] = a64_rewrite_mem_wb(words[j], &mc,
                                                                  base, delta, is_pre);
                                    deleted[i] = 1;
                                    deleted[mov_idx] = 1;
                                    if (inc.const_def_idx >= 0 &&
                                        !pinned[inc.const_def_idx] &&
                                        !a64_reg_live_from(inc.const_reg,
                                                           (size_t)inc.const_def_idx + 1,
                                                           be, words, deleted,
                                                           bb_live_out[b])) {
                                        deleted[inc.const_def_idx] = 1;
                                    }
                                    merges++;
                                    found = 1;
                                    bb_changed = 1;
                                    break;
                                }
                            }

                            /* 2b: POST/PRE via mem at j < i using [base], with (i, mov_idx)
                             * clean of base and tmp. */
                            if (!found &&
                                a64_range_clean(i, mov_idx, bmask | tmask, words, deleted)) {
                                for (size_t jj = i; jj > bs && !found; jj--) {
                                    size_t j = jj - 1;
                                    if (deleted[j]) continue;
                                    if (!pinned[j]) {
                                        A64MemCand mc;
                                        if (a64_parse_mem_cand(words[j], &mc) &&
                                            mc.rn == base &&
                                            (mc.disp == 0 || mc.disp == delta) &&
                                            a64_wb_legal(&mc, base, delta) &&
                                            a64_range_clean(j, i, bmask, words, deleted)) {
                                            int is_pre = (mc.disp == delta);
                                            words[j] = a64_rewrite_mem_wb(words[j], &mc,
                                                                          base, delta, is_pre);
                                            deleted[i] = 1;
                                            deleted[mov_idx] = 1;
                                            if (inc.const_def_idx >= 0 &&
                                                !pinned[inc.const_def_idx] &&
                                                !a64_reg_live_from(inc.const_reg,
                                                                   (size_t)inc.const_def_idx + 1,
                                                                   be, words, deleted,
                                                                   bb_live_out[b])) {
                                                deleted[inc.const_def_idx] = 1;
                                            }
                                            merges++;
                                            found = 1;
                                            bb_changed = 1;
                                            break;
                                        }
                                    }
                                    A64InsnInfo jinf = a64_decode_info(words[j]);
                                    if (jinf.is_barrier || jinf.is_branch ||
                                        jinf.is_ret || jinf.is_ind_br ||
                                        (jinf.use_gp & bmask) || (jinf.def_gp & bmask))
                                        break;
                                }
                            }
                        }
                    }
                }

                if (bb_changed) break;

                /* Update intra-BB constant map after instruction i. */
                for (int r = 0; r < 32; r++) {
                    if (inf.def_gp & (1u << (unsigned)r)) {
                        has_const[r] = 0;
                        const_def[r] = -1;
                    }
                }
                /* MOVZ Xd/Wd, #imm16, LSL #0 */
                if ((wi & 0x7F800000u) == 0x52800000u) {
                    int hw = (int)((wi >> 21) & 3u);
                    int rd = (int)(wi & 31u);
                    if (hw == 0 && rd < 31) {
                        has_const[rd] = 1;
                        const_val[rd] = (int64_t)((wi >> 5) & 0xFFFFu);
                        const_def[rd] = (int)i;
                    }
                }
                /* MOVN Xd, #imm16, LSL #0 (64-bit) */
                else if ((wi & 0xFF800000u) == 0x92800000u) {
                    int hw = (int)((wi >> 21) & 3u);
                    int rd = (int)(wi & 31u);
                    if (hw == 0 && rd < 31) {
                        has_const[rd] = 1;
                        const_val[rd] = ~(int64_t)((wi >> 5) & 0xFFFFu);
                        const_def[rd] = (int)i;
                    }
                }
            }
        }
    }

    /* Compact words and build old_word -> new_byte_off remap table. */
    uint32_t *remap = out_remap ? out_remap
                                : xmalloc((nwords + 1) * sizeof(uint32_t));
    uint32_t out_off = fn_start;
    for (size_t i = 0; i < nwords; i++) {
        remap[i] = out_off;
        if (!deleted[i]) {
            write_word_at(a, out_off, words[i]);
            out_off += 4u;
        }
    }
    remap[nwords] = out_off;

    if (out_off < fn_end) {
        /* Shift any trailing bytes after fn_end if caller did not pass end. */
        size_t tail = a->code.len - fn_end;
        if (tail > 0)
            memmove(a->code.data + out_off, a->code.data + fn_end, tail);
        a->code.len = out_off + tail;

        uint32_t delta_bytes = fn_end - out_off;
        for (size_t oi = a64_labord_lb(a, fn_start); oi < a->n_lab_order; oi++) {
            size_t i = (size_t)a->lab_order[oi];
            if (!a->labels[i].bound) continue;
            uint32_t p = a->labels[i].pos;
            if (p >= fn_start && p <= fn_end)
                a->labels[i].pos = remap[(p - fn_start) / 4u];
            else if (p > fn_end)
                a->labels[i].pos = p - delta_bytes;
        }
        for (size_t i = a64_fixup_lb(a, fn_start); i < a->nfixups; i++) {
            uint32_t p = a->fixups[i].at;
            if (p >= fn_start && p < fn_end)
                a->fixups[i].at = remap[(p - fn_start) / 4u];
            else if (p >= fn_end)
                a->fixups[i].at = p - delta_bytes;
        }
    }

    if (!out_remap) free(remap);
    free(bb_exit_live);
    free(bb_succ1);
    free(bb_succ0);
    free(bb_live_out);
    free(bb_live_in);
    free(bb_def);
    free(bb_use);
    free(br_target_bb);
    free(word_bb);
    free(bb_end);
    free(bb_start);
    free(leader);
    free(deleted);
    free(pinned);
    free(words);
    return merges;
}


/* ================================================================== */
/* Shared post-emission helpers for A64 machine-code passes           */
/* ================================================================== */

static void a64_init_identity_remap(uint32_t fn_start, uint32_t fn_end,
                                    uint32_t *out_remap) {
    if (!out_remap || fn_end < fn_start || ((fn_end - fn_start) & 3u)) return;
    size_t nw = (fn_end - fn_start) / 4u;
    for (size_t i = 0; i <= nw; i++)
        out_remap[i] = fn_start + (uint32_t)(i * 4u);
}

static void a64_mark_pinned_and_leaders(const A64Asm *a, uint32_t fn_start,
                                        uint32_t fn_end, const uint32_t *words,
                                        size_t nwords,
                                        const uint32_t *pinned_offs,
                                        size_t npinned, uint8_t *pinned,
                                        uint8_t *leader) {
    memset(pinned, 0, nwords);
    memset(leader, 0, nwords);

    size_t fx_lo = a64_fixup_lb(a, fn_start), fx_hi = a64_fixup_lb(a, fn_end);
    for (size_t i = fx_lo; i < fx_hi; i++) {
        uint32_t at = a->fixups[i].at;
        if (at >= fn_start && at < fn_end) {
            size_t wi = (at - fn_start) / 4u;
            pinned[wi] = 1;
            if (a->fixups[i].kind == A64_FIX_ADRP_ADD && wi + 1 < nwords)
                pinned[wi + 1] = 1;
        }
    }
    for (size_t i = 0; i < npinned; i++) {
        uint32_t at = pinned_offs[i];
        if (at >= fn_start && at < fn_end)
            pinned[(at - fn_start) / 4u] = 1;
    }

    leader[0] = 1;
    size_t lo_lo = a64_labord_lb(a, fn_start), lo_hi = a64_labord_lb(a, fn_end);
    for (size_t oi = lo_lo; oi < lo_hi; oi++) {
        size_t i = (size_t)a->lab_order[oi];
        if (!a->labels[i].bound) continue;
        uint32_t pos = a->labels[i].pos;
        if (pos >= fn_start && pos < fn_end)
            leader[(pos - fn_start) / 4u] = 1;
    }
    for (size_t i = 0; i < nwords; i++) {
        A64InsnInfo inf = a64_decode_info(words[i]);
        if ((inf.is_branch || inf.is_ret || inf.is_ind_br) && i + 1 < nwords)
            leader[i + 1] = 1;
    }
}

static void a64_compact_words(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                              const uint32_t *words, const uint8_t *deleted,
                              size_t nwords, uint32_t *out_remap) {
    uint32_t *remap = out_remap ? out_remap
                                : xmalloc((nwords + 1) * sizeof(uint32_t));
    uint32_t out_off = fn_start;
    for (size_t i = 0; i < nwords; i++) {
        remap[i] = out_off;
        if (!deleted[i]) {
            write_word_at(a, out_off, words[i]);
            out_off += 4u;
        }
    }
    remap[nwords] = out_off;

    if (out_off < fn_end) {
        size_t tail = a->code.len - fn_end;
        if (tail > 0)
            memmove(a->code.data + out_off, a->code.data + fn_end, tail);
        a->code.len = out_off + tail;

        uint32_t delta_bytes = fn_end - out_off;
        for (size_t oi = a64_labord_lb(a, fn_start); oi < a->n_lab_order; oi++) {
            size_t i = (size_t)a->lab_order[oi];
            if (!a->labels[i].bound) continue;
            uint32_t p = a->labels[i].pos;
            if (p >= fn_start && p <= fn_end)
                a->labels[i].pos = remap[(p - fn_start) / 4u];
            else if (p > fn_end)
                a->labels[i].pos = p - delta_bytes;
        }
        for (size_t i = a64_fixup_lb(a, fn_start); i < a->nfixups; i++) {
            uint32_t p = a->fixups[i].at;
            if (p >= fn_start && p < fn_end)
                a->fixups[i].at = remap[(p - fn_start) / 4u];
            else if (p >= fn_end)
                a->fixups[i].at = p - delta_bytes;
        }
    }

    if (!out_remap) free(remap);
}

/* ================================================================== */
/* Post-emission GCC -fcompare-elim pass (ARM64)                      */
/* ================================================================== */

static int a64_insn_reads_nzcv(uint32_t w, int *out_cond, int *out_kind) {
    /* B.cond: [31:24]=01010100, bit 4=0 */
    if ((w & 0xFF000010u) == 0x54000000u) {
        if (out_cond) *out_cond = (int)(w & 15u);
        if (out_kind) *out_kind = 1; /* B.cond */
        return 1;
    }
    /* CSEL / CSINC / CSINV / CSNEG: [28:21]=11010100, bit 29=0 */
    if ((w & 0x3FE00800u) == 0x1A800000u) {
        if (out_cond) *out_cond = (int)((w >> 12) & 15u);
        if (out_kind) *out_kind = 2; /* CSEL family */
        return 1;
    }
    /* ADC / ADCS / SBC / SBCS */
    if ((w & 0x1FE0FC00u) == 0x1A000000u) {
        if (out_kind) *out_kind = 3; /* unsupported consumer */
        return 1;
    }
    /* CCMP / CCMN */
    if ((w & 0x1FE00410u) == 0x1A400000u) {
        if (out_kind) *out_kind = 3;
        return 1;
    }
    return 0;
}

static int a64_insn_writes_nzcv(uint32_t w) {
    /* ADDS / SUBS (immediate, shifted reg, extended reg): bit 29 == 1 */
    if ((w & 0x3F800000u) == 0x31000000u) return 1;
    if ((w & 0x3F000000u) == 0x2B000000u) return 1;
    /* ANDS (immediate, shifted reg): opc == 3 */
    if ((w & 0x7F800000u) == 0x72000000u) return 1;
    if ((w & 0x7F000000u) == 0x6A000000u) return 1;
    /* ADCS / SBCS */
    if ((w & 0x3FE0FC00u) == 0x3A000000u) return 1;
    /* CCMP / CCMN */
    if ((w & 0x1FE00410u) == 0x1A400000u) return 1;
    /* FCMP */
    if ((w & 0x5F203C00u) == 0x1E202000u) return 1;
    /* BL / BLR */
    if ((w & 0xFC000000u) == 0x94000000u) return 1;
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) return 1;
    return 0;
}

/* Parse CMP Rn, #0 (SUBS ZR, Rn, #0) or TST Rn, Rn (ANDS ZR, Rn, Rn).
 * Returns 1 if matched, setting *out_rn and *out_is64. */
static int a64_parse_cmp_zero(uint32_t w, int *out_rn, int *out_is64) {
    /* SUBS WZR/XZR, Rn, #0, LSL #0 */
    if ((w & 0x7FFFFC1Fu) == 0x7100001Fu) {
        int rn = (int)((w >> 5) & 31u);
        if (rn < 31) {
            *out_rn = rn;
            *out_is64 = (int)((w >> 31) & 1u);
            return 1;
        }
    }
    /* ANDS WZR/XZR, Rn, Rn, LSL #0 */
    if ((w & 0x7FE0FC1Fu) == 0x6A00001Fu) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        if (rn == rm && rn < 31) {
            *out_rn = rn;
            *out_is64 = (int)((w >> 31) & 1u);
            return 1;
        }
    }
    return 0;
}

/* Parse a non-flag-setting ALU producer (ADD/SUB/AND, imm or shifted-reg)
 * writing rd < 31.  Returns:
 *   1 = ADD/SUB (ADDS/SUBS sets N, Z, C, V where V may be 1 on signed ovf)
 *   2 = AND     (ANDS sets N, Z, C=0, V=0)
 *   0 = not a candidate. */
static int a64_parse_alu_producer(uint32_t w, int *out_rd, int *out_is64,
                                  uint32_t *out_flag_word) {
    int rd = (int)(w & 31u);
    if (rd >= 31) return 0;
    int is64 = (int)((w >> 31) & 1u);
    /* ADD / SUB immediate (S == 0) */
    if ((w & 0x3F800000u) == 0x11000000u) {
        *out_rd = rd;
        *out_is64 = is64;
        *out_flag_word = w | (1u << 29);
        return 1;
    }
    /* ADD / SUB shifted register (S == 0, bit 21 == 0) */
    if ((w & 0x3F200000u) == 0x0B000000u) {
        *out_rd = rd;
        *out_is64 = is64;
        *out_flag_word = w | (1u << 29);
        return 1;
    }
    /* AND immediate (opc == 0) */
    if ((w & 0x7F800000u) == 0x12000000u) {
        *out_rd = rd;
        *out_is64 = is64;
        *out_flag_word = w | (3u << 29);
        return 2;
    }
    /* AND shifted register (opc == 0, N == 0) */
    if ((w & 0x7F200000u) == 0x0A000000u) {
        *out_rd = rd;
        *out_is64 = is64;
        *out_flag_word = w | (3u << 29);
        return 2;
    }
    return 0;
}

/* Map a condition code that was valid after 'CMP r, #0' (N=sign, Z=zero,
 * C=1, V=0) to the exact equivalent condition code after ADDS/SUBS (kind=1)
 * or ANDS (kind=2).  Returns -1 if no exact single-cond equivalent exists.
 * Note: this mapping commutes with 'cond ^ 1', so it is exact for both
 * B.cond / CSEL (direct cond) and CSET (CSINC with inverted cond). */
static int a64_remap_cond_for_alu(int cond, int alu_kind) {
    switch (cond) {
    case A64_EQ: return A64_EQ;
    case A64_NE: return A64_NE;
    case A64_MI: return A64_MI;
    case A64_PL: return A64_PL;
    case A64_HI: return A64_NE; /* cmp r,#0 has C=1, so HI (C&&!Z) == NE */
    case A64_LS: return A64_EQ; /* cmp r,#0 has C=1, so LS (!C||Z) == EQ */
    case A64_LT: return (alu_kind == 1) ? A64_MI : A64_LT;
    case A64_GE: return (alu_kind == 1) ? A64_PL : A64_GE;
    case A64_LE: return (alu_kind == 2) ? A64_LE : -1; /* needs V==0 */
    case A64_GT: return (alu_kind == 2) ? A64_GT : -1; /* needs V==0 */
    default:     return -1; /* CS/CC/VS/VC/AL: C/V differ */
    }
}

static uint32_t a64_rewrite_cond_word(uint32_t w, int kind, int new_cond) {
    if (kind == 1) /* B.cond */
        return (w & ~0xFu) | ((uint32_t)new_cond & 0xFu);
    /* CSEL / CSINC / CSINV / CSNEG */
    return (w & ~(0xFu << 12)) | (((uint32_t)new_cond & 0xFu) << 12);
}

int a64_compare_elim(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                     const uint32_t *pinned_offs, size_t npinned,
                     uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) ||
        fn_end > a->code.len) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    size_t nwords = (fn_end - fn_start) / 4u;
    uint32_t *words   = xmalloc(nwords * sizeof(uint32_t));
    uint8_t  *pinned  = xmalloc(nwords);
    uint8_t  *deleted = xmalloc(nwords);
    uint8_t  *leader  = xmalloc(nwords);
    memcpy(words, a->code.data + fn_start, nwords * 4u);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    int eliminated = 0;
    size_t bs = 0;
    while (bs < nwords) {
        size_t be = bs + 1;
        while (be < nwords && !leader[be]) be++;

        for (size_t i = bs; i < be; i++) {
            if (deleted[i] || pinned[i]) continue;
            int cmp_rn = -1, cmp_is64 = 0;
            if (!a64_parse_cmp_zero(words[i], &cmp_rn, &cmp_is64)) continue;

            /* 1. Scan forward in this BB to collect all NZCV consumers. */
            size_t cons_idx[16];
            int cons_kind[16];
            int cons_cond[16];
            int ncons = 0;
            int fwd_ok = 1;
            for (size_t k = i + 1; k < be; k++) {
                if (deleted[k]) continue;
                uint32_t wk = words[k];
                int ccond = 0, ckind = 0;
                if (a64_insn_reads_nzcv(wk, &ccond, &ckind)) {
                    if (ckind == 3 || ncons >= 16) { fwd_ok = 0; break; }
                    cons_idx[ncons] = k;
                    cons_kind[ncons] = ckind;
                    cons_cond[ncons] = ccond;
                    ncons++;
                }
                if (a64_insn_writes_nzcv(wk)) break;
                A64InsnInfo kinf = a64_decode_info(wk);
                if (kinf.is_barrier) { fwd_ok = 0; break; }
                if (kinf.is_branch || kinf.is_ret || kinf.is_ind_br) break;
            }
            if (!fwd_ok || ncons == 0) continue;

            /* 2. Scan backward in this BB for the defining ALU op of cmp_rn. */
            uint32_t rmask = 1u << (unsigned)cmp_rn;
            for (size_t jj = i; jj > bs; jj--) {
                size_t j = jj - 1;
                if (deleted[j]) continue;
                uint32_t wj = words[j];

                int alu_rd = -1, alu_is64 = 0;
                uint32_t flag_word = 0;
                int alu_kind = a64_parse_alu_producer(wj, &alu_rd, &alu_is64,
                                                      &flag_word);
                if (alu_kind && alu_rd == cmp_rn) {
                    if (!pinned[j] && alu_is64 == cmp_is64) {
                        int all_ok = 1;
                        int new_conds[16];
                        for (int ci = 0; ci < ncons; ci++) {
                            int nc = a64_remap_cond_for_alu(cons_cond[ci],
                                                            alu_kind);
                            if (nc < 0) { all_ok = 0; break; }
                            new_conds[ci] = nc;
                        }
                        if (all_ok) {
                            words[j] = flag_word;
                            for (int ci = 0; ci < ncons; ci++) {
                                words[cons_idx[ci]] = a64_rewrite_cond_word(
                                    words[cons_idx[ci]], cons_kind[ci],
                                    new_conds[ci]);
                            }
                            deleted[i] = 1;
                            eliminated++;
                        }
                    }
                    break;
                }

                /* Intervening instruction must not touch cmp_rn (def) or NZCV. */
                if (a64_insn_writes_nzcv(wj) ||
                    a64_insn_reads_nzcv(wj, NULL, NULL))
                    break;
                A64InsnInfo jinf = a64_decode_info(wj);
                if (jinf.is_barrier || jinf.is_branch || jinf.is_ret ||
                    jinf.is_ind_br || (jinf.def_gp & rmask))
                    break;
            }
        }
        bs = be;
    }

    if (eliminated > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(leader);
    free(deleted);
    free(pinned);
    free(words);
    return eliminated;
}

/* ================================================================== */
/* Post-emission GCC -fcprop-registers pass (ARM64)                   */
/* ================================================================== */

typedef struct {
    int     gp64[31];
    int     gp32[31];
    int     gp_age[31];
    uint8_t gp_zext32[31];

    int     fp32[32];
    int     fp64[32];
    int     fp128[32];
    int     fp_age[32];
    uint8_t fp_zwidth[32]; /* 32, 64, or 128 */

    int     tick;
} A64CpropState;

static void a64_cp_reset(A64CpropState *st) {
    for (int i = 0; i < 31; i++) {
        st->gp64[i] = i;
        st->gp32[i] = i;
        st->gp_age[i] = i;
        st->gp_zext32[i] = 0;
    }
    for (int i = 0; i < 32; i++) {
        st->fp32[i] = i;
        st->fp64[i] = i;
        st->fp128[i] = i;
        st->fp_age[i] = i;
        st->fp_zwidth[i] = 128;
    }
    st->tick = 64;
}

static void a64_ring_unlink(int *ring, int n, int r) {
    if (ring[r] == r) return;
    int prev = r;
    for (int k = 0; k < n; k++) {
        if (ring[prev] == r) {
            ring[prev] = ring[r];
            ring[r] = r;
            return;
        }
        prev = ring[prev];
    }
    ring[r] = r;
}

static void a64_ring_join(int *ring, int dst, int src) {
    if (dst == src) return;
    ring[dst] = ring[src];
    ring[src] = dst;
}

static int a64_ring_contains(const int *ring, int n, int a, int b) {
    if (a == b) return 1;
    int cur = ring[a];
    for (int k = 0; k < n && cur != a; k++) {
        if (cur == b) return 1;
        cur = ring[cur];
    }
    return 0;
}

static int a64_ring_oldest(const int *ring, const int *age, int n, int r) {
    int best = r;
    int cur = ring[r];
    for (int k = 0; k < n && cur != r; k++) {
        if (age[cur] < age[best]) best = cur;
        cur = ring[cur];
    }
    return best;
}

static void a64_cp_kill_gp(A64CpropState *st, int r, int zext32) {
    if (r < 0 || r >= 31) return;
    a64_ring_unlink(st->gp64, 31, r);
    a64_ring_unlink(st->gp32, 31, r);
    st->gp_age[r] = ++st->tick;
    st->gp_zext32[r] = (uint8_t)(zext32 ? 1 : 0);
}

static void a64_cp_kill_fp(A64CpropState *st, int v, uint8_t zwidth) {
    if (v < 0 || v >= 32) return;
    a64_ring_unlink(st->fp32, 32, v);
    a64_ring_unlink(st->fp64, 32, v);
    a64_ring_unlink(st->fp128, 32, v);
    st->fp_age[v] = ++st->tick;
    st->fp_zwidth[v] = zwidth;
}

static void a64_cp_kill_all_fp(A64CpropState *st) {
    for (int v = 0; v < 32; v++) a64_cp_kill_fp(st, v, 128);
}

static int a64_cp_gp_oldest(const A64CpropState *st, int r, int is64) {
    if (r < 0 || r >= 31) return r;
    return a64_ring_oldest(is64 ? st->gp64 : st->gp32, st->gp_age, 31, r);
}

static int a64_cp_fp_oldest(const A64CpropState *st, int v, int width) {
    if (v < 0 || v >= 32) return v;
    const int *ring = (width == 32) ? st->fp32
                    : (width == 64) ? st->fp64 : st->fp128;
    return a64_ring_oldest(ring, st->fp_age, 32, v);
}

/* Parse GP MOV (ORR Rd, ZR, Rm): returns 1 if matched. */
static int a64_parse_gp_mov(uint32_t w, int *out_rd, int *out_rm,
                            int *out_is64) {
    if ((w & 0x7FE0FFE0u) == 0x2A0003E0u) {
        int rd = (int)(w & 31u);
        int rm = (int)((w >> 16) & 31u);
        if (rd < 31 && rm < 31) {
            *out_rd = rd;
            *out_rm = rm;
            *out_is64 = (int)((w >> 31) & 1u);
            return 1;
        }
    }
    return 0;
}

/* Parse FP/SIMD register copy:
 *   FMOV Sd, Sn -> width 32
 *   FMOV Dd, Dn -> width 64
 *   MOV Vd.16B, Vn.16B (ORR Vd.16B, Vn.16B, Vn.16B) -> width 128 */
static int a64_parse_fp_mov(uint32_t w, int *out_vd, int *out_vn,
                            int *out_width) {
    if ((w & 0xFFFFFC00u) == 0x1E204000u) {
        *out_vd = (int)(w & 31u);
        *out_vn = (int)((w >> 5) & 31u);
        *out_width = 32;
        return 1;
    }
    if ((w & 0xFFFFFC00u) == 0x1E604000u) {
        *out_vd = (int)(w & 31u);
        *out_vn = (int)((w >> 5) & 31u);
        *out_width = 64;
        return 1;
    }
    if ((w & 0xFFE0FC00u) == 0x4EA01C00u) {
        int rm = (int)((w >> 16) & 31u);
        int rn = (int)((w >> 5) & 31u);
        if (rm == rn) {
            *out_vd = (int)(w & 31u);
            *out_vn = rn;
            *out_width = 128;
            return 1;
        }
    }
    return 0;
}

int a64_cprop_registers(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                        const uint32_t *pinned_offs, size_t npinned,
                        uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) ||
        fn_end > a->code.len) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    size_t nwords = (fn_end - fn_start) / 4u;
    uint32_t *words   = xmalloc(nwords * sizeof(uint32_t));
    uint8_t  *pinned  = xmalloc(nwords);
    uint8_t  *deleted = xmalloc(nwords);
    uint8_t  *leader  = xmalloc(nwords);
    memcpy(words, a->code.data + fn_start, nwords * 4u);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    int changes = 0;
    int ndel = 0;
    A64CpropState st;

    size_t bs = 0;
    while (bs < nwords) {
        size_t be = bs + 1;
        while (be < nwords && !leader[be]) be++;

        a64_cp_reset(&st);

        for (size_t i = bs; i < be; i++) {
            uint32_t w = words[i];

            /* 1. Handle GP MOV copy directly (may delete or rewrite). */
            int mrd = 0, mrm = 0, mis64 = 0;
            if (!pinned[i] && a64_parse_gp_mov(w, &mrd, &mrm, &mis64)) {
                if (mis64) {
                    if (a64_ring_contains(st.gp64, 31, mrd, mrm)) {
                        deleted[i] = 1;
                        ndel++;
                        changes++;
                        continue;
                    }
                    int best = a64_cp_gp_oldest(&st, mrm, 1);
                    if (best != mrm) {
                        w = (w & ~(31u << 16)) | ((uint32_t)best << 16);
                        words[i] = w;
                        mrm = best;
                        changes++;
                    }
                    int src_z = st.gp_zext32[mrm];
                    a64_cp_kill_gp(&st, mrd, src_z);
                    a64_ring_join(st.gp64, mrd, mrm);
                    a64_ring_join(st.gp32, mrd, mrm);
                    continue;
                } else {
                    if (st.gp_zext32[mrd] &&
                        a64_ring_contains(st.gp32, 31, mrd, mrm)) {
                        deleted[i] = 1;
                        ndel++;
                        changes++;
                        continue;
                    }
                    int best = a64_cp_gp_oldest(&st, mrm, 0);
                    if (best != mrm) {
                        w = (w & ~(31u << 16)) | ((uint32_t)best << 16);
                        words[i] = w;
                        mrm = best;
                        changes++;
                    }
                    int src_z = st.gp_zext32[mrm];
                    a64_cp_kill_gp(&st, mrd, 1);
                    a64_ring_join(st.gp32, mrd, mrm);
                    if (src_z)
                        a64_ring_join(st.gp64, mrd, mrm);
                    continue;
                }
            }

            /* 2. Handle FP/SIMD MOV copy directly (may delete or rewrite). */
            int fvd = 0, fvn = 0, fvw = 0;
            if (!pinned[i] && a64_parse_fp_mov(w, &fvd, &fvn, &fvw)) {
                int redundant = 0;
                if (fvw == 32 && st.fp_zwidth[fvd] <= 32 &&
                    a64_ring_contains(st.fp32, 32, fvd, fvn))
                    redundant = 1;
                else if (fvw == 64 && st.fp_zwidth[fvd] <= 64 &&
                         a64_ring_contains(st.fp64, 32, fvd, fvn))
                    redundant = 1;
                else if (fvw == 128 &&
                         a64_ring_contains(st.fp128, 32, fvd, fvn))
                    redundant = 1;
                if (redundant) {
                    deleted[i] = 1;
                    ndel++;
                    changes++;
                    continue;
                }
                int best = a64_cp_fp_oldest(&st, fvn, fvw);
                if (best != fvn) {
                    if (fvw == 128)
                        w = (w & ~((31u << 16) | (31u << 5)))
                          | ((uint32_t)best << 16) | ((uint32_t)best << 5);
                    else
                        w = (w & ~(31u << 5)) | ((uint32_t)best << 5);
                    words[i] = w;
                    fvn = best;
                    changes++;
                }
                uint8_t src_zw = st.fp_zwidth[fvn];
                a64_cp_kill_fp(&st, fvd, (uint8_t)fvw);
                if (fvw == 32) {
                    a64_ring_join(st.fp32, fvd, fvn);
                    if (src_zw <= 32) {
                        a64_ring_join(st.fp64, fvd, fvn);
                        a64_ring_join(st.fp128, fvd, fvn);
                    }
                } else if (fvw == 64) {
                    a64_ring_join(st.fp32, fvd, fvn);
                    a64_ring_join(st.fp64, fvd, fvn);
                    if (src_zw <= 64)
                        a64_ring_join(st.fp128, fvd, fvn);
                } else {
                    a64_ring_join(st.fp32, fvd, fvn);
                    a64_ring_join(st.fp64, fvd, fvn);
                    a64_ring_join(st.fp128, fvd, fvn);
                    st.fp_zwidth[fvd] = src_zw;
                }
                continue;
            }

            /* 3. Rewrite source operands of non-pinned recognized insns. */
            if (!pinned[i]) {
                uint32_t orig_w = w;
                int sf = (int)((w >> 31) & 1u);

                /* ADD/SUB immediate: rn [9:5] (31 == SP) */
                if ((w & 0x1F800000u) == 0x11000000u) {
                    int rn = (int)((w >> 5) & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, sf);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                }
                /* ADD/SUB shifted reg, Logical shifted reg, CSEL family,
                 * Data-processing 2-source (UDIV/SDIV/LSLV/LSRV/ASRV/RORV):
                 * rn [9:5], rm [20:16] (31 == ZR) */
                else if ((w & 0x1F200000u) == 0x0B000000u ||
                         (w & 0x1F000000u) == 0x0A000000u ||
                         (w & 0x3FE00800u) == 0x1A800000u ||
                         (w & 0x5FE00000u) == 0x1AC00000u) {
                    int rn = (int)((w >> 5) & 31u);
                    int rm = (int)((w >> 16) & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, sf);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                    if (rm < 31) {
                        int nr = a64_cp_gp_oldest(&st, rm, sf);
                        w = (w & ~(31u << 16)) | ((uint32_t)nr << 16);
                    }
                }
                /* Logical immediate, SBFM/UBFM (opc != 1), Data-proc 1-src */
                else if ((w & 0x1F800000u) == 0x12000000u ||
                         ((w & 0x1F800000u) == 0x13000000u &&
                          (((w >> 29) & 3u) != 1u)) ||
                         (w & 0x5FE00000u) == 0x5AC00000u) {
                    int rn = (int)((w >> 5) & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, sf);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                }
                /* MADD / MSUB / MUL (op31 == 0: all regs have width sf) */
                else if ((w & 0x7FE00000u) == 0x1B000000u) {
                    int rn = (int)((w >> 5) & 31u);
                    int rm = (int)((w >> 16) & 31u);
                    int ra = (int)((w >> 10) & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, sf);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                    if (rm < 31) {
                        int nr = a64_cp_gp_oldest(&st, rm, sf);
                        w = (w & ~(31u << 16)) | ((uint32_t)nr << 16);
                    }
                    if (ra < 31) {
                        int nr = a64_cp_gp_oldest(&st, ra, sf);
                        w = (w & ~(31u << 10)) | ((uint32_t)nr << 10);
                    }
                }
                /* Single-reg Load/Store (unsigned imm or unscaled non-wb) */
                else if ((w & 0x3B000000u) == 0x39000000u ||
                         ((w & 0x3B200C00u) == 0x38000000u)) {
                    int size = (int)((w >> 30) & 3u);
                    int v    = (int)((w >> 26) & 1u);
                    int opc  = (int)((w >> 22) & 3u);
                    int rn   = (int)((w >> 5) & 31u);
                    int rt   = (int)(w & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, 1);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                    if (!v && opc == 0 && rt < 31) {
                        int nr = a64_cp_gp_oldest(&st, rt, size == 3);
                        w = (w & ~31u) | (uint32_t)nr;
                    } else if (v && opc == 0 && (size == 2 || size == 3)) {
                        int nr = a64_cp_fp_oldest(&st, rt, size == 3 ? 64 : 32);
                        w = (w & ~31u) | (uint32_t)nr;
                    } else if (v && opc == 2 && size == 0) {
                        int nr = a64_cp_fp_oldest(&st, rt, 128);
                        w = (w & ~31u) | (uint32_t)nr;
                    }
                }
                /* Pair Load/Store (offset mode only: amode == 2) */
                else if ((w & 0x3B800000u) == 0x29000000u) {
                    int opc  = (int)((w >> 30) & 3u);
                    int v    = (int)((w >> 26) & 1u);
                    int lbit = (int)((w >> 22) & 1u);
                    int rn   = (int)((w >> 5) & 31u);
                    if (rn < 31) {
                        int nr = a64_cp_gp_oldest(&st, rn, 1);
                        w = (w & ~(31u << 5)) | ((uint32_t)nr << 5);
                    }
                    if (!v && !lbit) {
                        int rt  = (int)(w & 31u);
                        int rt2 = (int)((w >> 10) & 31u);
                        int is64p = (opc == 2);
                        if (rt < 31) {
                            int nr = a64_cp_gp_oldest(&st, rt, is64p);
                            w = (w & ~31u) | (uint32_t)nr;
                        }
                        if (rt2 < 31) {
                            int nr = a64_cp_gp_oldest(&st, rt2, is64p);
                            w = (w & ~(31u << 10)) | ((uint32_t)nr << 10);
                        }
                    }
                }
                /* Scalar FP 2-source (FADD/FSUB/FMUL/FDIV) */
                else if ((w & 0x5F200C00u) == 0x1E200800u) {
                    int type = (int)((w >> 22) & 3u);
                    if (type == 0 || type == 1) {
                        int fw = type ? 64 : 32;
                        int rn = (int)((w >> 5) & 31u);
                        int rm = (int)((w >> 16) & 31u);
                        int nrn = a64_cp_fp_oldest(&st, rn, fw);
                        int nrm = a64_cp_fp_oldest(&st, rm, fw);
                        w = (w & ~((31u << 16) | (31u << 5)))
                          | ((uint32_t)nrm << 16) | ((uint32_t)nrn << 5);
                    }
                }
                /* Scalar FP 1-source (FABS/FNEG/FSQRT/FCVT) */
                else if ((w & 0x5F207C00u) == 0x1E204000u) {
                    int type = (int)((w >> 22) & 3u);
                    if (type == 0 || type == 1) {
                        int fw = type ? 64 : 32;
                        int rn = (int)((w >> 5) & 31u);
                        int nrn = a64_cp_fp_oldest(&st, rn, fw);
                        w = (w & ~(31u << 5)) | ((uint32_t)nrn << 5);
                    }
                }
                /* Scalar FP compare (FCMP) */
                else if ((w & 0x5F203C00u) == 0x1E202000u) {
                    int type = (int)((w >> 22) & 3u);
                    if (type == 0 || type == 1) {
                        int fw = type ? 64 : 32;
                        int rn = (int)((w >> 5) & 31u);
                        int nrn = a64_cp_fp_oldest(&st, rn, fw);
                        w = (w & ~(31u << 5)) | ((uint32_t)nrn << 5);
                        if (((w >> 3) & 1u) == 0) {
                            int rm = (int)((w >> 16) & 31u);
                            int nrm = a64_cp_fp_oldest(&st, rm, fw);
                            w = (w & ~(31u << 16)) | ((uint32_t)nrm << 16);
                        }
                    }
                }
                /* Scalar FP <-> GP conversion & FMOV */
                else if ((w & 0x5F20FC00u) == 0x1E200000u) {
                    int type   = (int)((w >> 22) & 3u);
                    int opcode = (int)((w >> 16) & 7u);
                    int rn     = (int)((w >> 5) & 31u);
                    if (opcode == 2 || opcode == 3 || opcode == 7) {
                        if (rn < 31) {
                            int nrn = a64_cp_gp_oldest(&st, rn, sf);
                            w = (w & ~(31u << 5)) | ((uint32_t)nrn << 5);
                        }
                    } else if (type == 0 || type == 1) {
                        int fw = type ? 64 : 32;
                        int nrn = a64_cp_fp_oldest(&st, rn, fw);
                        w = (w & ~(31u << 5)) | ((uint32_t)nrn << 5);
                    }
                }

                if (w != orig_w) {
                    words[i] = w;
                    changes++;
                }
            }

            /* 4. Update equivalence state based on instruction defs / calls / barriers. */
            if ((w & 0xFC000000u) == 0x94000000u ||
                (w & 0xFFFFFC1Fu) == 0xD63F0000u) {
                for (int r = 0; r <= 18; r++) a64_cp_kill_gp(&st, r, 0);
                a64_cp_kill_gp(&st, 30, 0);
                a64_cp_kill_all_fp(&st);
                continue;
            }

            A64InsnInfo inf = a64_decode_info(w);
            if (inf.is_barrier) {
                a64_cp_reset(&st);
                continue;
            }

            if (inf.def_gp) {
                int writes_zext32 = 0;
                int sf = (int)((w >> 31) & 1u);
                if (!sf &&
                    ((w & 0x1F800000u) == 0x11000000u ||
                     (w & 0x1F000000u) == 0x0B000000u ||
                     (w & 0x1F800000u) == 0x12800000u ||
                     (w & 0x1F800000u) == 0x12000000u ||
                     (w & 0x1F000000u) == 0x0A000000u ||
                     (w & 0x1F800000u) == 0x13000000u ||
                     (w & 0x1F800000u) == 0x13800000u ||
                     (w & 0x1FE00000u) == 0x1A800000u ||
                     (w & 0x5FE00000u) == 0x1AC00000u ||
                     (w & 0x5FE00000u) == 0x5AC00000u ||
                     (w & 0x1F000000u) == 0x1B000000u)) {
                    writes_zext32 = 1;
                }
                for (int r = 0; r < 31; r++) {
                    if (inf.def_gp & (1u << (unsigned)r))
                        a64_cp_kill_gp(&st, r, writes_zext32);
                }
            }

            /* Kill defined FP registers. */
            if ((w & 0x3B000000u) == 0x39000000u ||
                (w & 0x3B200000u) == 0x38000000u ||
                (w & 0x3B200C00u) == 0x38200800u) {
                int v = (int)((w >> 26) & 1u);
                int opc = (int)((w >> 22) & 3u);
                if (v && (opc == 1 || opc == 3)) {
                    int size = (int)((w >> 30) & 3u);
                    uint8_t zw = (opc == 3) ? 128 : (size == 2 ? 32 : size == 3 ? 64 : 128);
                    a64_cp_kill_fp(&st, (int)(w & 31u), zw);
                }
            } else if ((w & 0x3A000000u) == 0x28000000u) {
                int v = (int)((w >> 26) & 1u);
                int lbit = (int)((w >> 22) & 1u);
                if (v && lbit) {
                    int opc = (int)((w >> 30) & 3u);
                    uint8_t zw = (opc == 0) ? 32 : (opc == 1) ? 64 : 128;
                    a64_cp_kill_fp(&st, (int)(w & 31u), zw);
                    a64_cp_kill_fp(&st, (int)((w >> 10) & 31u), zw);
                }
            } else if ((w & 0x5F200C00u) == 0x1E200800u ||
                       (w & 0x5F207C00u) == 0x1E204000u) {
                int type = (int)((w >> 22) & 3u);
                uint8_t zw = (type == 0) ? 32 : (type == 1) ? 64 : 128;
                a64_cp_kill_fp(&st, (int)(w & 31u), zw);
            } else if ((w & 0x5F20FC00u) == 0x1E200000u) {
                int opcode = (int)((w >> 16) & 7u);
                if (opcode == 2 || opcode == 3 || opcode == 7) {
                    int type = (int)((w >> 22) & 3u);
                    uint8_t zw = (type == 0) ? 32 : (type == 1) ? 64 : 128;
                    a64_cp_kill_fp(&st, (int)(w & 31u), zw);
                }
            } else if ((w & 0x5F203C00u) == 0x1E202000u) {
                /* FCMP: does not define any FP register. */
            } else if (((w >> 25) & 0xFu) == 0x7u ||
                       ((w >> 25) & 0xFu) == 0xFu) {
                a64_cp_kill_all_fp(&st);
            }
        }
        bs = be;
    }

    if (ndel > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else if (changes > 0) {
        for (size_t i = 0; i < nwords; i++)
            write_word_at(a, fn_start + (uint32_t)(i * 4u), words[i]);
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(leader);
    free(deleted);
    free(pinned);
    free(words);
    return changes;
}

/* ================================================================== */
/* Post-emission GCC -fcombine-stack-adjustments pass (ARM64)         */
/* ================================================================== */

static int a64_parse_sp_adj(uint32_t w, int64_t *out_delta) {
    /* ADD SP, SP, #imm (64-bit, non-flag-setting): [31:23]=100100010, Rn=31, Rd=31 */
    if ((w & 0xFF8003FFu) == 0x910003FFu) {
        uint32_t imm12 = (w >> 10) & 0xFFFu;
        uint32_t sh = (w >> 22) & 1u;
        *out_delta = (int64_t)(imm12 << (sh ? 12u : 0u));
        return 1;
    }
    /* SUB SP, SP, #imm (64-bit, non-flag-setting): [31:23]=110100010, Rn=31, Rd=31 */
    if ((w & 0xFF8003FFu) == 0xD10003FFu) {
        uint32_t imm12 = (w >> 10) & 0xFFFu;
        uint32_t sh = (w >> 22) & 1u;
        *out_delta = -(int64_t)(imm12 << (sh ? 12u : 0u));
        return 1;
    }
    return 0;
}

static int a64_encode_sp_adj(int64_t delta, uint32_t *out_w) {
    if (delta == 0) return 0;
    uint32_t base = (delta > 0) ? 0x910003FFu : 0xD10003FFu;
    uint64_t mag = (uint64_t)(delta > 0 ? delta : -delta);
    if (mag <= 4095u) {
        *out_w = base | ((uint32_t)mag << 10);
        return 1;
    }
    if ((mag & 0xFFFu) == 0 && (mag >> 12) <= 4095u) {
        *out_w = base | (1u << 22) | ((uint32_t)(mag >> 12) << 10);
        return 1;
    }
    return 0;
}

static int a64_mem_size_bytes(uint32_t w) {
    /* Single-register unsigned-immediate or unscaled load/store */
    if ((w & 0x3B000000u) == 0x39000000u ||
        (w & 0x3B200C00u) == 0x38000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        if (v && size == 0 && (opc & 2)) return 16;
        return 1 << size;
    }
    /* Pair signed-offset load/store */
    if ((w & 0x3B800000u) == 0x29000000u) {
        int opc = (int)((w >> 30) & 3u);
        int v   = (int)((w >> 26) & 1u);
        if (!v) return (opc == 2) ? 8 : 4;
        return (opc == 0) ? 4 : (opc == 1) ? 8 : 16;
    }
    return 0;
}

/* Try to shift a non-writeback [SP, #off] memory instruction by +shift_bytes.
 * Returns 1 and writes *out_w if the new offset is encodable and >= 0. */
static int a64_shift_sp_mem(uint32_t w, int64_t shift_bytes, uint32_t *out_w) {
    A64MemCand mc;
    if (!a64_parse_mem_cand(w, &mc) || mc.rn != 31) return 0;
    int64_t new_disp = (int64_t)mc.disp + shift_bytes;
    if (new_disp < 0) return 0;
    /* Single-reg unsigned immediate */
    if ((w & 0x3B000000u) == 0x39000000u) {
        int sz = a64_mem_size_bytes(w);
        if (sz <= 0 || (new_disp % sz) != 0) return 0;
        int64_t scaled = new_disp / sz;
        if (scaled < 0 || scaled > 4095) return 0;
        *out_w = (w & ~(0xFFFu << 10)) | ((uint32_t)scaled << 10);
        return 1;
    }
    /* Single-reg unscaled (LDUR/STUR) */
    if ((w & 0x3B200C00u) == 0x38000000u) {
        if (new_disp < -256 || new_disp > 255) return 0;
        *out_w = (w & ~(0x1FFu << 12)) | (((uint32_t)new_disp & 0x1FFu) << 12);
        return 1;
    }
    /* Pair signed-offset (LDP/STP) */
    if ((w & 0x3B800000u) == 0x29000000u) {
        if (mc.scale <= 0 || (new_disp % mc.scale) != 0) return 0;
        int64_t scaled = new_disp / mc.scale;
        if (scaled < -64 || scaled > 63) return 0;
        *out_w = (w & ~(0x7Fu << 15)) | (((uint32_t)scaled & 0x7Fu) << 15);
        return 1;
    }
    return 0;
}

int a64_combine_stack_adjustments(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                                  const uint32_t *pinned_offs, size_t npinned,
                                  uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) != 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }
    size_t nwords = (fn_end - fn_start) / 4u;
    if (nwords == 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    for (size_t i = 0; i < nwords; i++)
        words[i] = read_word_at(a, fn_start + (uint32_t)(i * 4u));

    uint8_t *pinned = xmalloc(nwords);
    uint8_t *leader = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    int changes = 0;
    size_t ndel = 0;

    /* 1. Eliminate standalone zero-net SP adjustments. */
    for (size_t i = 0; i < nwords; i++) {
        if (pinned[i]) continue;
        int64_t d = 0;
        if (a64_parse_sp_adj(words[i], &d) && d == 0) {
            deleted[i] = 1;
            ndel++;
            changes++;
        }
    }

    /* 2. Combine SP adjustments within each basic block until fixed point. */
    size_t bs = 0;
    while (bs < nwords) {
        size_t be = bs + 1;
        while (be < nwords && !leader[be]) be++;

        int progress = 1;
        while (progress) {
            progress = 0;
            for (size_t i = bs; i < be; i++) {
                if (deleted[i] || pinned[i]) continue;
                int64_t d1 = 0;
                if (!a64_parse_sp_adj(words[i], &d1)) continue;

                int has_sp_mem = 0;
                int ok = 1;
                size_t match_j = be;
                int64_t d2 = 0;

                for (size_t j = i + 1; j < be; j++) {
                    if (deleted[j]) continue;
                    if (pinned[j]) { ok = 0; break; }

                    int64_t dj = 0;
                    if (a64_parse_sp_adj(words[j], &dj)) {
                        match_j = j;
                        d2 = dj;
                        break;
                    }

                    A64InsnInfo inf = a64_decode_info(words[j]);
                    int is_call = ((words[j] & 0xFC000000u) == 0x94000000u ||
                                   (words[j] & 0xFFFFFC1Fu) == 0xD63F0000u);
                    if (inf.is_branch || is_call || inf.is_ret ||
                        inf.is_ind_br || inf.is_barrier) {
                        ok = 0;
                        break;
                    }

                    int touches_sp = ((inf.use_gp | inf.def_gp) & (1u << 31)) != 0;
                    if (!touches_sp) continue;

                    /* Only cross non-writeback [SP, #off] memory ops when
                     * delaying a deallocation (d1 > 0), shifting their offsets
                     * by +d1 so SP stays lower (more allocated) across them. */
                    if (d1 > 0) {
                        uint32_t shifted = 0;
                        if (a64_shift_sp_mem(words[j], d1, &shifted)) {
                            has_sp_mem = 1;
                            continue;
                        }
                    }
                    ok = 0;
                    break;
                }

                if (!ok || match_j >= be) continue;

                int64_t combined = d1 + d2;
                uint32_t new_w = 0;
                if (combined != 0 && !a64_encode_sp_adj(combined, &new_w))
                    continue;

                /* Shift any intervening [SP, #off] ops when delaying d1 > 0. */
                if (has_sp_mem) {
                    for (size_t k = i + 1; k < match_j; k++) {
                        if (deleted[k]) continue;
                        A64InsnInfo inf = a64_decode_info(words[k]);
                        if (((inf.use_gp | inf.def_gp) & (1u << 31)) != 0) {
                            uint32_t shifted = 0;
                            a64_shift_sp_mem(words[k], d1, &shifted);
                            words[k] = shifted;
                        }
                    }
                }

                if (combined == 0) {
                    deleted[i] = 1;
                    deleted[match_j] = 1;
                    ndel += 2;
                } else if (!has_sp_mem && combined < 0) {
                    /* Allocate earlier, delete second adjustment. */
                    words[i] = new_w;
                    deleted[match_j] = 1;
                    ndel++;
                } else {
                    /* Delay deallocation (or combined after shifted mem ops). */
                    deleted[i] = 1;
                    words[match_j] = new_w;
                    ndel++;
                }
                changes++;
                progress = 1;
                break;
            }
        }
        bs = be;
    }

    if (ndel > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else if (changes > 0) {
        for (size_t i = 0; i < nwords; i++)
            write_word_at(a, fn_start + (uint32_t)(i * 4u), words[i]);
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(deleted);
    free(leader);
    free(pinned);
    free(words);
    return changes;
}

/* ================================================================== */
/* Post-emission GCC -fdse pass (ARM64)                               */
/* ================================================================== */

static int a64_find_priv_slot(const A64PrivSlot *slots, size_t nslots,
                              int base_reg, int32_t off, int32_t size) {
    if (size <= 0) return -1;
    for (size_t i = 0; i < nslots; i++) {
        if (slots[i].base_reg == base_reg &&
            off >= slots[i].off &&
            off + size <= slots[i].off + slots[i].size) {
            return (int)i;
        }
    }
    return -1;
}

static uint64_t a64_slot_byte_mask(int32_t rel_off, int32_t size) {
    if (rel_off < 0 || size <= 0 || rel_off + size > 64) return 0;
    if (size == 64) return ~0ULL;
    return (((1ULL << (unsigned)size) - 1ULL) << (unsigned)rel_off);
}

/* Return FP register bitmask (v0..v31) written by w, or ~0u if conservative. */
static uint32_t a64_insn_def_fp_mask(uint32_t w) {
    if ((w & 0xFC000000u) == 0x94000000u ||
        (w & 0xFFFFFC1Fu) == 0xD63F0000u)
        return 0xFFFFFFFFu;
    if ((w & 0x3B000000u) == 0x39000000u ||
        (w & 0x3B200000u) == 0x38000000u ||
        (w & 0x3B200C00u) == 0x38200800u) {
        int v = (int)((w >> 26) & 1u);
        int opc = (int)((w >> 22) & 3u);
        if (v && (opc == 1 || opc == 3))
            return 1u << (unsigned)(w & 31u);
        return 0;
    }
    if ((w & 0x3A000000u) == 0x28000000u) {
        int v = (int)((w >> 26) & 1u);
        int lbit = (int)((w >> 22) & 1u);
        if (v && lbit)
            return (1u << (unsigned)(w & 31u)) |
                   (1u << (unsigned)((w >> 10) & 31u));
        return 0;
    }
    if ((w & 0x5F200C00u) == 0x1E200800u ||
        (w & 0x5F207C00u) == 0x1E204000u) {
        return 1u << (unsigned)(w & 31u);
    }
    if ((w & 0x5F20FC00u) == 0x1E200000u) {
        int opcode = (int)((w >> 16) & 7u);
        if (opcode == 2 || opcode == 3 || opcode == 7)
            return 1u << (unsigned)(w & 31u);
        return 0;
    }
    if ((w & 0x5F203C00u) == 0x1E202000u) return 0; /* FCMP */
    if (((w >> 25) & 0xFu) == 0x7u || ((w >> 25) & 0xFu) == 0xFu)
        return 0xFFFFFFFFu;
    return 0;
}

typedef struct {
    int     slot;
    int32_t off;
    int32_t size;
    int     is_gp;
    int     reg;
} A64DseFact;

int a64_dse(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
            const uint32_t *pinned_offs, size_t npinned,
            const A64PrivSlot *priv_slots, size_t npriv_slots,
            uint32_t *out_remap) {
    if (!a || !priv_slots || npriv_slots == 0 ||
        fn_end <= fn_start || ((fn_end - fn_start) & 3u) != 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }
    size_t nwords = (fn_end - fn_start) / 4u;
    if (nwords == 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    for (size_t i = 0; i < nwords; i++)
        words[i] = read_word_at(a, fn_start + (uint32_t)(i * 4u));

    uint8_t *pinned = xmalloc(nwords);
    uint8_t *leader = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    uint64_t *killed = xmalloc(npriv_slots * sizeof(uint64_t));
    int changes = 0;
    size_t ndel = 0;

    size_t bs = 0;
    while (bs < nwords) {
        size_t be = bs + 1;
        while (be < nwords && !leader[be]) be++;

        /* ---- Pass A: Forward redundant load-then-store / dup-store ---- */
        A64DseFact facts[32];
        int nfacts = 0;

        for (size_t i = bs; i < be; i++) {
            uint32_t w = words[i];
            A64InsnInfo inf = a64_decode_info(w);
            int is_call = ((w & 0xFC000000u) == 0x94000000u ||
                           (w & 0xFFFFFC1Fu) == 0xD63F0000u);
            if (is_call || inf.is_barrier || inf.is_branch ||
                inf.is_ret || inf.is_ind_br) {
                nfacts = 0;
                continue;
            }

            A64MemCand mc;
            if (a64_parse_mem_cand(w, &mc)) {
                int sz = a64_mem_size_bytes(w);
                if (!mc.is_pair && sz > 0) {
                    int s = a64_find_priv_slot(priv_slots, npriv_slots,
                                               mc.rn, mc.disp, sz);
                    if (mc.is_load) {
                        /* Kill facts using dst reg. */
                        int nw = 0;
                        for (int f = 0; f < nfacts; f++) {
                            if (facts[f].is_gp == mc.is_gp && facts[f].reg == mc.rt)
                                continue;
                            facts[nw++] = facts[f];
                        }
                        nfacts = nw;
                        if (s >= 0 && (!mc.is_gp || mc.rt < 31) && nfacts < 32) {
                            facts[nfacts].slot = s;
                            facts[nfacts].off = mc.disp;
                            facts[nfacts].size = sz;
                            facts[nfacts].is_gp = mc.is_gp;
                            facts[nfacts].reg = mc.rt;
                            nfacts++;
                        }
                        continue;
                    } else {
                        /* Store to private slot: check if redundant writeback. */
                        if (s >= 0 && !pinned[i] && (!mc.is_gp || mc.rt < 31)) {
                            int redundant = 0;
                            for (int f = 0; f < nfacts; f++) {
                                if (facts[f].slot == s &&
                                    facts[f].off == mc.disp &&
                                    facts[f].size == sz &&
                                    facts[f].is_gp == mc.is_gp &&
                                    facts[f].reg == mc.rt) {
                                    redundant = 1;
                                    break;
                                }
                            }
                            if (redundant) {
                                deleted[i] = 1;
                                ndel++;
                                changes++;
                                continue;
                            }
                        }
                        /* Invalidate facts overlapping this store. */
                        if (s >= 0) {
                            int nw = 0;
                            for (int f = 0; f < nfacts; f++) {
                                if (facts[f].slot == s &&
                                    !(mc.disp + sz <= facts[f].off ||
                                      facts[f].off + facts[f].size <= mc.disp))
                                    continue;
                                facts[nw++] = facts[f];
                            }
                            nfacts = nw;
                            if ((!mc.is_gp || mc.rt < 31) && nfacts < 32) {
                                facts[nfacts].slot = s;
                                facts[nfacts].off = mc.disp;
                                facts[nfacts].size = sz;
                                facts[nfacts].is_gp = mc.is_gp;
                                facts[nfacts].reg = mc.rt;
                                nfacts++;
                            }
                        }
                        continue;
                    }
                } else if (mc.is_pair && sz > 0) {
                    /* Pair load/store: invalidate dst regs or overlapping slots. */
                    if (mc.is_load) {
                        int nw = 0;
                        for (int f = 0; f < nfacts; f++) {
                            if (facts[f].is_gp == mc.is_gp &&
                                (facts[f].reg == mc.rt || facts[f].reg == mc.rt2))
                                continue;
                            facts[nw++] = facts[f];
                        }
                        nfacts = nw;
                    } else {
                        int nw = 0;
                        for (int f = 0; f < nfacts; f++) {
                            const A64PrivSlot *ps = &priv_slots[facts[f].slot];
                            if (ps->base_reg == mc.rn &&
                                !(mc.disp + 2 * sz <= facts[f].off ||
                                  facts[f].off + facts[f].size <= mc.disp))
                                continue;
                            facts[nw++] = facts[f];
                        }
                        nfacts = nw;
                    }
                    continue;
                }
            }

            /* Non-tracked instruction: invalidate written GP/FP regs and bases. */
            uint32_t def_fp = a64_insn_def_fp_mask(w);
            int nw = 0;
            for (int f = 0; f < nfacts; f++) {
                int base = priv_slots[facts[f].slot].base_reg;
                if ((inf.def_gp & (1u << (unsigned)base)) != 0) continue;
                if (facts[f].is_gp) {
                    if ((inf.def_gp & (1u << (unsigned)facts[f].reg)) != 0)
                        continue;
                } else {
                    if ((def_fp & (1u << (unsigned)facts[f].reg)) != 0)
                        continue;
                }
                facts[nw++] = facts[f];
            }
            nfacts = nw;
        }

        /* ---- Pass B: Backward interval dead-store elimination ---- */
        memset(killed, 0, npriv_slots * sizeof(uint64_t));
        for (size_t idx = be; idx > bs; idx--) {
            size_t i = idx - 1;
            if (deleted[i]) continue;
            uint32_t w = words[i];
            A64InsnInfo inf = a64_decode_info(w);

            int is_call = ((w & 0xFC000000u) == 0x94000000u ||
                           (w & 0xFFFFFC1Fu) == 0xD63F0000u);
            if (is_call || inf.is_barrier || inf.is_branch ||
                inf.is_ret || inf.is_ind_br) {
                memset(killed, 0, npriv_slots * sizeof(uint64_t));
                continue;
            }

            A64MemCand mc;
            if (a64_parse_mem_cand(w, &mc)) {
                int sz = a64_mem_size_bytes(w);
                if (!mc.is_pair && sz > 0) {
                    int s = a64_find_priv_slot(priv_slots, npriv_slots,
                                               mc.rn, mc.disp, sz);
                    if (s >= 0 && priv_slots[s].size <= 64) {
                        uint64_t m = a64_slot_byte_mask(
                            mc.disp - priv_slots[s].off, sz);
                        if (mc.is_load) {
                            killed[s] &= ~m;
                        } else {
                            if (!pinned[i] && m != 0 && (killed[s] & m) == m) {
                                deleted[i] = 1;
                                ndel++;
                                changes++;
                            } else {
                                killed[s] |= m;
                            }
                        }
                    }
                    continue;
                } else if (mc.is_pair && sz > 0) {
                    int s0 = a64_find_priv_slot(priv_slots, npriv_slots,
                                                mc.rn, mc.disp, sz);
                    int s1 = a64_find_priv_slot(priv_slots, npriv_slots,
                                                mc.rn, mc.disp + sz, sz);
                    uint64_t m0 = (s0 >= 0 && priv_slots[s0].size <= 64)
                        ? a64_slot_byte_mask(mc.disp - priv_slots[s0].off, sz) : 0;
                    uint64_t m1 = (s1 >= 0 && priv_slots[s1].size <= 64)
                        ? a64_slot_byte_mask(mc.disp + sz - priv_slots[s1].off, sz) : 0;
                    if (mc.is_load) {
                        if (s0 >= 0) killed[s0] &= ~m0;
                        if (s1 >= 0) killed[s1] &= ~m1;
                    } else {
                        if (!pinned[i] && s0 >= 0 && s1 >= 0 && m0 != 0 && m1 != 0 &&
                            (killed[s0] & m0) == m0 && (killed[s1] & m1) == m1) {
                            deleted[i] = 1;
                            ndel++;
                            changes++;
                        } else {
                            if (s0 >= 0) killed[s0] |= m0;
                            if (s1 >= 0) killed[s1] |= m1;
                        }
                    }
                    continue;
                }
            }

            /* If FP or SP is modified, clear killed masks for that base. */
            if (inf.def_gp & ((1u << 29) | (1u << 31))) {
                for (size_t s = 0; s < npriv_slots; s++) {
                    if (inf.def_gp & (1u << (unsigned)priv_slots[s].base_reg))
                        killed[s] = 0;
                }
            }
            /* Conservative: if an unrecognized address-taking ADD/SUB reads FP/SP
             * into another reg, clear masks for that base. */
            if (inf.use_gp & ((1u << 29) | (1u << 31))) {
                for (size_t s = 0; s < npriv_slots; s++) {
                    if (inf.use_gp & (1u << (unsigned)priv_slots[s].base_reg))
                        killed[s] = 0;
                }
            }
        }

        bs = be;
    }

    if (ndel > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(killed);
    free(deleted);
    free(leader);
    free(pinned);
    free(words);
    return changes;
}

/* ================================================================== */
/* Post-emission GCC -fif-conversion2 pass (ARM64)                    */
/* ================================================================== */

enum {
    A64_SIMP_NONE = 0,
    A64_SIMP_MOV_REG,   /* ORR rd, ZR, rm */
    A64_SIMP_MOV_ZERO,  /* MOVZ rd, #0 */
    A64_SIMP_MOV_ONE,   /* MOVZ rd, #1 */
    A64_SIMP_MOV_NEG1,  /* MOVN rd, #0 */
    A64_SIMP_INC_SELF,  /* ADD rd, rd, #1 */
    A64_SIMP_NEG_SELF,  /* SUB rd, ZR, rd */
    A64_SIMP_MVN_SELF,  /* ORN rd, ZR, rd */
    A64_SIMP_OTHER_GP,  /* Any other safe non-mem non-NZCV GP op writing rd */
    A64_SIMP_FMOV,      /* FMOV sd/dd, sm/dm */
};

typedef struct {
    int kind;
    int rd;
    int rm;
    int is64;
    uint32_t use_gp;
} A64SimpleOp;

static int a64_parse_simple_op(uint32_t w, A64SimpleOp *op) {
    memset(op, 0, sizeof *op);
    if (a64_insn_writes_nzcv(w)) return 0;

    /* FMOV Sd, Sn / Dd, Dn: [31]=0, [29:24]=011110, [21:10]=100000010000 */
    if ((w & 0xFF3FFC00u) == 0x1E204000u) {
        int type = (int)((w >> 22) & 3u);
        if (type == 0 || type == 1) {
            op->kind = A64_SIMP_FMOV;
            op->rd = (int)(w & 31u);
            op->rm = (int)((w >> 5) & 31u);
            op->is64 = type;
            return 1;
        }
        return 0;
    }

    int sf = (int)((w >> 31) & 1u);
    int rd = (int)(w & 31u);
    if (rd >= 31) return 0;

    /* MOV rd, rm (ORR rd, ZR, rm, LSL #0) */
    if ((w & 0x7FE0FFE0u) == 0x2A0003E0u) {
        int rm = (int)((w >> 16) & 31u);
        if (rm < 31) {
            op->kind = A64_SIMP_MOV_REG;
            op->rd = rd;
            op->rm = rm;
            op->is64 = sf;
            op->use_gp = 1u << (unsigned)rm;
            return 1;
        }
    }
    /* MOVZ rd, #imm16, LSL #hw */
    if ((w & 0x7F800000u) == 0x52800000u) {
        uint32_t hw = (w >> 21) & 3u;
        uint32_t imm16 = (w >> 5) & 0xFFFFu;
        op->rd = rd;
        op->is64 = sf;
        if (hw == 0 && imm16 == 0) op->kind = A64_SIMP_MOV_ZERO;
        else if (hw == 0 && imm16 == 1) op->kind = A64_SIMP_MOV_ONE;
        else op->kind = A64_SIMP_OTHER_GP;
        return 1;
    }
    /* MOVN rd, #imm16, LSL #hw */
    if ((w & 0x7F800000u) == 0x12800000u) {
        uint32_t hw = (w >> 21) & 3u;
        uint32_t imm16 = (w >> 5) & 0xFFFFu;
        op->rd = rd;
        op->is64 = sf;
        op->kind = (hw == 0 && imm16 == 0) ? A64_SIMP_MOV_NEG1 : A64_SIMP_OTHER_GP;
        return 1;
    }
    /* ADD/SUB immediate (non-flag-setting): [30:23] = 00100010 / 10100010 */
    if ((w & 0x3F800000u) == 0x11000000u) {
        int rn = (int)((w >> 5) & 31u);
        if (rn >= 31) return 0; /* don't touch SP */
        int is_sub = (int)((w >> 30) & 1u);
        uint32_t imm12 = (w >> 10) & 0xFFFu;
        uint32_t sh = (w >> 22) & 1u;
        op->rd = rd;
        op->is64 = sf;
        op->use_gp = 1u << (unsigned)rn;
        if (!is_sub && rn == rd && sh == 0 && imm12 == 1)
            op->kind = A64_SIMP_INC_SELF;
        else
            op->kind = A64_SIMP_OTHER_GP;
        return 1;
    }
    /* ADD/SUB shifted register (non-flag-setting): [28:24]=01011, bit29=0 */
    if ((w & 0x3F200000u) == 0x0B000000u) {
        int is_sub = (int)((w >> 30) & 1u);
        int rn = (int)((w >> 5) & 31u);
        int rm = (int)((w >> 16) & 31u);
        uint32_t imm6 = (w >> 10) & 0x3Fu;
        uint32_t shift = (w >> 22) & 3u;
        op->rd = rd;
        op->is64 = sf;
        op->use_gp = (rn < 31 ? (1u << (unsigned)rn) : 0u) |
                     (rm < 31 ? (1u << (unsigned)rm) : 0u);
        if (is_sub && rn == 31 && rm == rd && shift == 0 && imm6 == 0)
            op->kind = A64_SIMP_NEG_SELF;
        else
            op->kind = A64_SIMP_OTHER_GP;
        return 1;
    }
    /* Logical shifted register (non-flag-setting): AND/ORR/ORN/EOR/BIC */
    if ((w & 0x7F000000u) == 0x0A000000u ||
        (w & 0x7F000000u) == 0x2A000000u ||
        (w & 0x7F000000u) == 0x4A000000u) {
        int opc = (int)((w >> 29) & 3u);
        int nbit = (int)((w >> 21) & 1u);
        int rn = (int)((w >> 5) & 31u);
        int rm = (int)((w >> 16) & 31u);
        uint32_t imm6 = (w >> 10) & 0x3Fu;
        uint32_t shift = (w >> 22) & 3u;
        op->rd = rd;
        op->is64 = sf;
        op->use_gp = (rn < 31 ? (1u << (unsigned)rn) : 0u) |
                     (rm < 31 ? (1u << (unsigned)rm) : 0u);
        if (opc == 1 && nbit == 1 && rn == 31 && rm == rd &&
            shift == 0 && imm6 == 0)
            op->kind = A64_SIMP_MVN_SELF;
        else
            op->kind = A64_SIMP_OTHER_GP;
        return 1;
    }
    /* Bitfield / shift immediate (UBFM/SBFM) */
    if ((w & 0x7F800000u) == 0x13000000u ||
        (w & 0x7F800000u) == 0x53000000u) {
        int rn = (int)((w >> 5) & 31u);
        op->rd = rd;
        op->is64 = sf;
        op->use_gp = (rn < 31 ? (1u << (unsigned)rn) : 0u);
        op->kind = A64_SIMP_OTHER_GP;
        return 1;
    }
    return 0;
}

static uint32_t a64_enc_csel_op(int is64, uint32_t op_bits,
                                int rd, int rn, int rm, int cond) {
    /* CSEL:  op_bits = 0x1A800000u (op=0, o2=0)
     * CSINC: op_bits = 0x1A800400u (op=0, o2=1)
     * CSINV: op_bits = 0x5A800000u (op=1, o2=0)
     * CSNEG: op_bits = 0x5A800400u (op=1, o2=1) */
    return (is64 ? 0x80000000u : 0u) | op_bits
         | ((uint32_t)(rm & 31) << 16)
         | ((uint32_t)(cond & 15) << 12)
         | ((uint32_t)(rn & 31) << 5)
         | (uint32_t)(rd & 31);
}

static uint32_t a64_enc_fcsel(int is64, int rd, int rn, int rm, int cond) {
    /* FCSEL Sd/Dd, Sn/Dn, Sm/Dm, cond:
     * 0001 1110 <type:2> 1 <Rm:5> <cond:4> 11 <Rn:5> <Rd:5> */
    return 0x1E200C00u
         | (is64 ? (1u << 22) : 0u)
         | ((uint32_t)(rm & 31) << 16)
         | ((uint32_t)(cond & 15) << 12)
         | ((uint32_t)(rn & 31) << 5)
         | (uint32_t)(rd & 31);
}

int a64_if_conversion2(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                       const uint32_t *pinned_offs, size_t npinned,
                       uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) != 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }
    size_t nwords = (fn_end - fn_start) / 4u;
    if (nwords < 2) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    for (size_t i = 0; i < nwords; i++)
        words[i] = read_word_at(a, fn_start + (uint32_t)(i * 4u));

    uint8_t *ext_pinned = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    int *fix_at = xmalloc(nwords * sizeof(int));
    uint32_t *in_br = xmalloc((nwords + 1) * sizeof(uint32_t));
    uint8_t *has_lbl = xmalloc(nwords + 1);
    size_t drop_lo = a64_fixup_lb(a, fn_start);
    size_t drop_hi = drop_lo;
    uint8_t *drop_fix = a->nfixups ? xmalloc(a->nfixups - drop_lo) : NULL;

    memset(ext_pinned, 0, nwords);
    memset(deleted, 0, nwords);
    memset(in_br, 0, (nwords + 1) * sizeof(uint32_t));
    memset(has_lbl, 0, nwords + 1);
    if (drop_fix) {
        drop_hi = a64_fixup_lb(a, fn_end);
        memset(drop_fix, 0, drop_hi - drop_lo);
    }
    for (size_t i = 0; i < nwords; i++) fix_at[i] = -1;

    for (size_t i = 0; i < npinned; i++) {
        uint32_t at = pinned_offs[i];
        if (at >= fn_start && at < fn_end)
            ext_pinned[(at - fn_start) / 4u] = 1;
    }
    size_t lo_lo = a64_labord_lb(a, fn_start), lo_hi = a64_labord_ub(a, fn_end);
    for (size_t oi = lo_lo; oi < lo_hi; oi++) {
        size_t i = (size_t)a->lab_order[oi];
        if (!a->labels[i].bound) continue;
        uint32_t pos = a->labels[i].pos;
        if (pos >= fn_start && pos <= fn_end)
            has_lbl[(pos - fn_start) / 4u] = 1;
    }
    /* Fixups located in this function.  Branch fixups elsewhere cannot
     * target a label inside it: intra-function fixups are resolved to
     * labels of the same function, and branches between functions go
     * through relocations (c->xcall), which are pinned separately. */
    size_t fx_lo = a64_fixup_lb(a, fn_start), fx_hi = a64_fixup_lb(a, fn_end);
    for (size_t i = fx_lo; i < fx_hi; i++) {
        uint32_t at = a->fixups[i].at;
        int kind = a->fixups[i].kind;
        if (at >= fn_start && at < fn_end) {
            size_t wi = (at - fn_start) / 4u;
            if (kind == A64_FIX_B19 || kind == A64_FIX_B26) {
                fix_at[wi] = (int)i;
            } else {
                ext_pinned[wi] = 1;
                if (kind == A64_FIX_ADRP_ADD && wi + 1 < nwords)
                    ext_pinned[wi + 1] = 1;
            }
        }
        int lab = a->fixups[i].label;
        if (lab >= 0 && (size_t)lab < a->nlabels && a->labels[lab].bound) {
            uint32_t pos = a->labels[lab].pos;
            if (pos >= fn_start && pos <= fn_end)
                in_br[(pos - fn_start) / 4u]++;
        }
    }

    int changes = 0;
    size_t ndel = 0;

    for (size_t i = 0; i < nwords; i++) {
        if (deleted[i] || ext_pinned[i]) continue;
        uint32_t w0 = words[i];
        /* Match B.<inv_cond> L_target: [31:24]=01010100, bit4=0 */
        if ((w0 & 0xFF000010u) != 0x54000000u) continue;
        int fi0 = fix_at[i];
        if (fi0 < 0 || a->fixups[fi0].kind != A64_FIX_B19) continue;
        int lab0 = a->fixups[fi0].label;
        if (lab0 < 0 || (size_t)lab0 >= a->nlabels || !a->labels[lab0].bound)
            continue;
        uint32_t tpos0 = a->labels[lab0].pos;
        if (tpos0 < fn_start || tpos0 > fn_end) continue;
        size_t ti0 = (tpos0 - fn_start) / 4u;
        int inv_cond = (int)(w0 & 15u);
        if (inv_cond >= 14) continue; /* AL/NV */
        int cond = inv_cond ^ 1;

        /* ---- Pattern A1: 1-insn triangle: B.<inv> +2; op; L_join: ---- */
        if (ti0 == i + 2 && i + 1 < nwords &&
            !has_lbl[i + 1] && !ext_pinned[i + 1] && fix_at[i + 1] < 0) {
            A64SimpleOp op;
            if (a64_parse_simple_op(words[i + 1], &op)) {
                uint32_t csel_w = 0;
                int matched = 1;
                if (op.kind == A64_SIMP_MOV_REG)
                    csel_w = a64_enc_csel_op(op.is64, 0x1A800000u, op.rd, op.rm, op.rd, cond);
                else if (op.kind == A64_SIMP_MOV_ZERO)
                    csel_w = a64_enc_csel_op(op.is64, 0x1A800000u, op.rd, 31, op.rd, cond);
                else if (op.kind == A64_SIMP_MOV_ONE)
                    csel_w = a64_enc_csel_op(op.is64, 0x1A800400u, op.rd, op.rd, 31, inv_cond);
                else if (op.kind == A64_SIMP_MOV_NEG1)
                    csel_w = a64_enc_csel_op(op.is64, 0x5A800000u, op.rd, op.rd, 31, inv_cond);
                else if (op.kind == A64_SIMP_INC_SELF)
                    csel_w = a64_enc_csel_op(op.is64, 0x1A800400u, op.rd, op.rd, op.rd, inv_cond);
                else if (op.kind == A64_SIMP_NEG_SELF)
                    csel_w = a64_enc_csel_op(op.is64, 0x5A800400u, op.rd, op.rd, op.rd, inv_cond);
                else if (op.kind == A64_SIMP_MVN_SELF)
                    csel_w = a64_enc_csel_op(op.is64, 0x5A800000u, op.rd, op.rd, op.rd, inv_cond);
                else if (op.kind == A64_SIMP_FMOV)
                    csel_w = a64_enc_fcsel(op.is64, op.rd, op.rm, op.rd, cond);
                else
                    matched = 0;

                if (matched) {
                    words[i] = csel_w;
                    deleted[i + 1] = 1;
                    drop_fix[fi0 - drop_lo] = 1;
                    ndel++;
                    changes++;
                    i += 1;
                    continue;
                }
            }
        }

        /* ---- Pattern A2: 2-insn triangle using scratch reg (X16/X17) ---- */
        if (ti0 == i + 3 && i + 2 < nwords &&
            !has_lbl[i + 1] && !has_lbl[i + 2] &&
            !ext_pinned[i + 1] && !ext_pinned[i + 2] &&
            fix_at[i + 1] < 0 && fix_at[i + 2] < 0) {
            A64SimpleOp op1, op2;
            if (a64_parse_simple_op(words[i + 1], &op1) &&
                a64_parse_simple_op(words[i + 2], &op2) &&
                op1.kind != A64_SIMP_FMOV && op2.kind == A64_SIMP_MOV_REG &&
                (op1.rd == 16 || op1.rd == 17) &&
                op2.rm == op1.rd && op2.rd != op1.rd) {
                uint32_t csel_w = a64_enc_csel_op(op2.is64, 0x1A800000u,
                                                  op2.rd, op1.rd, op2.rd, cond);
                words[i] = words[i + 1];
                words[i + 1] = csel_w;
                deleted[i + 2] = 1;
                drop_fix[fi0 - drop_lo] = 1;
                ndel++;
                changes++;
                i += 2;
                continue;
            }
        }

        /* ---- Pattern B: Short diamond ----
         *   i:   B.<inv_cond> L_else (ti0 == i+3, in_br[i+3] == 1)
         *   i+1: then_op
         *   i+2: B L_join            (ti2 == i+4)
         *   i+3: L_else: else_op
         *   i+4: L_join:
         */
        if (ti0 == i + 3 && i + 3 < nwords && in_br[i + 3] == 1 &&
            !has_lbl[i + 1] && !has_lbl[i + 2] &&
            !ext_pinned[i + 1] && !ext_pinned[i + 2] && !ext_pinned[i + 3] &&
            fix_at[i + 1] < 0 && fix_at[i + 3] < 0) {
            uint32_t w2 = words[i + 2];
            int fi2 = fix_at[i + 2];
            if ((w2 & 0xFC000000u) == 0x14000000u &&
                fi2 >= 0 && a->fixups[fi2].kind == A64_FIX_B26) {
                int lab2 = a->fixups[fi2].label;
                if (lab2 >= 0 && (size_t)lab2 < a->nlabels &&
                    a->labels[lab2].bound &&
                    a->labels[lab2].pos == fn_start + (uint32_t)((i + 4) * 4u)) {
                    A64SimpleOp top, eop;
                    if (a64_parse_simple_op(words[i + 1], &top) &&
                        a64_parse_simple_op(words[i + 3], &eop) &&
                        top.rd == eop.rd && top.is64 == eop.is64) {
                        uint32_t out0 = 0, out1 = 0;
                        int nout = 0;

                        if (top.kind == A64_SIMP_FMOV && eop.kind == A64_SIMP_FMOV) {
                            out0 = a64_enc_fcsel(top.is64, top.rd, top.rm, eop.rm, cond);
                            nout = 1;
                        } else if (top.kind != A64_SIMP_FMOV && eop.kind != A64_SIMP_FMOV) {
                            int t_reg = (top.kind == A64_SIMP_MOV_REG) ? top.rm :
                                        (top.kind == A64_SIMP_MOV_ZERO) ? 31 : -1;
                            int e_reg = (eop.kind == A64_SIMP_MOV_REG) ? eop.rm :
                                        (eop.kind == A64_SIMP_MOV_ZERO) ? 31 : -1;
                            if (t_reg >= 0 && e_reg >= 0) {
                                out0 = a64_enc_csel_op(top.is64, 0x1A800000u,
                                                       top.rd, t_reg, e_reg, cond);
                                nout = 1;
                            } else if (t_reg >= 0 && eop.kind == A64_SIMP_MOV_ONE) {
                                out0 = a64_enc_csel_op(top.is64, 0x1A800400u,
                                                       top.rd, t_reg, 31, cond);
                                nout = 1;
                            } else if (top.kind == A64_SIMP_MOV_ONE && e_reg >= 0) {
                                out0 = a64_enc_csel_op(top.is64, 0x1A800400u,
                                                       top.rd, e_reg, 31, inv_cond);
                                nout = 1;
                            } else if (t_reg >= 0 && eop.kind == A64_SIMP_MOV_NEG1) {
                                out0 = a64_enc_csel_op(top.is64, 0x5A800000u,
                                                       top.rd, t_reg, 31, cond);
                                nout = 1;
                            } else if (top.kind == A64_SIMP_MOV_NEG1 && e_reg >= 0) {
                                out0 = a64_enc_csel_op(top.is64, 0x5A800000u,
                                                       top.rd, e_reg, 31, inv_cond);
                                nout = 1;
                            } else if (e_reg >= 0 && e_reg != top.rd) {
                                /* Execute then_op into rd, then CSEL rd, rd, e_reg, cond */
                                out0 = words[i + 1];
                                out1 = a64_enc_csel_op(top.is64, 0x1A800000u,
                                                       top.rd, top.rd, e_reg, cond);
                                nout = 2;
                            } else if (t_reg >= 0 && t_reg != eop.rd) {
                                /* Execute else_op into rd, then CSEL rd, t_reg, rd, cond */
                                out0 = words[i + 3];
                                out1 = a64_enc_csel_op(top.is64, 0x1A800000u,
                                                       top.rd, t_reg, top.rd, cond);
                                nout = 2;
                            }
                        }

                        if (nout == 1) {
                            words[i] = out0;
                            deleted[i + 1] = 1;
                            deleted[i + 2] = 1;
                            deleted[i + 3] = 1;
                            drop_fix[fi0 - drop_lo] = 1;
                            drop_fix[fi2 - drop_lo] = 1;
                            ndel += 3;
                            changes++;
                            i += 3;
                            continue;
                        } else if (nout == 2) {
                            words[i] = out0;
                            words[i + 1] = out1;
                            deleted[i + 2] = 1;
                            deleted[i + 3] = 1;
                            drop_fix[fi0 - drop_lo] = 1;
                            drop_fix[fi2 - drop_lo] = 1;
                            ndel += 2;
                            changes++;
                            i += 3;
                            continue;
                        }
                    }
                }
            }
        }
    }

    if (ndel > 0) {
        if (drop_fix) {
            /* Only fixups located in this function can be dropped; keep the
             * prefix, compact the function's range, shift the suffix. */
            size_t wf = drop_lo;
            for (size_t k = drop_lo; k < drop_hi; k++) {
                if (!drop_fix[k - drop_lo]) a->fixups[wf++] = a->fixups[k];
            }
            if (wf != drop_hi && drop_hi < a->nfixups)
                memmove(&a->fixups[wf], &a->fixups[drop_hi],
                        (a->nfixups - drop_hi) * sizeof(A64Fixup));
            a->nfixups = wf + (a->nfixups - drop_hi);
        }
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(drop_fix);
    free(has_lbl);
    free(in_br);
    free(fix_at);
    free(deleted);
    free(ext_pinned);
    free(words);
    return changes;
}

/* ================================================================== */
/* Post-emission GCC -ffold-mem-offsets pass on A64 word stream       */
/* ================================================================== */

static int a64_add_i64_ok(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
        return 0;
    *out = a + b;
    return 1;
}

/* Parse 64-bit ADD/SUB/ADDS/SUBS (immediate) computing a GP register != SP/XZR.
 * Returns 1 on match. */
static int a64_parse_fold_add_sub(uint32_t w, int *out_rd, int *out_rn,
                                  int64_t *out_imm, int *out_sets_flags) {
    uint32_t op = w & 0xFF800000u;
    int sign = 0, sets_flags = 0;
    if (op == 0x91000000u)      { sign = 1;  sets_flags = 0; } /* ADD  */
    else if (op == 0xD1000000u) { sign = -1; sets_flags = 0; } /* SUB  */
    else if (op == 0xB1000000u) { sign = 1;  sets_flags = 1; } /* ADDS */
    else if (op == 0xF1000000u) { sign = -1; sets_flags = 1; } /* SUBS */
    else return 0;

    int rd = (int)(w & 31u);
    int rn = (int)((w >> 5) & 31u);
    if (rd == 31) return 0; /* Never touch SP adjustments or CMP/CMN (XZR) */

    int64_t imm12 = (int64_t)((w >> 10) & 0xFFFu);
    if ((w >> 22) & 1u) imm12 <<= 12;

    *out_rd = rd;
    *out_rn = rn;
    *out_imm = (sign > 0) ? imm12 : -imm12;
    *out_sets_flags = sets_flags;
    return 1;
}

typedef struct {
    int      kind;          /* 1 = single-reg (uimm or unscaled), 2 = pair */
    int      rn;            /* base register 0..31 (31=SP) */
    int64_t  disp;          /* current signed byte displacement */
    int      scale;         /* access alignment scale (1,2,4,8,16) */
    int      is_load;
    uint32_t nonbase_use;   /* GP bits used as stored data (not base) */
} A64FoldMem;

static int a64_parse_fold_mem(uint32_t w, A64FoldMem *out) {
    memset(out, 0, sizeof *out);
    /* Single-register unsigned-immediate: [29:27]=111, [25:24]=01 */
    if ((w & 0x3B000000u) == 0x39000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        if (!v && size == 3 && opc >= 2) return 0; /* PRFM / reserved */
        if (!v && size == 2 && opc == 3) return 0;
        if (v && size != 0 && (opc & 2)) return 0;
        int scale = (v && size == 0 && (opc & 2)) ? 16 : (1 << size);
        int imm12 = (int)((w >> 10) & 0xFFFu);
        int rn    = (int)((w >> 5) & 31u);
        int rt    = (int)(w & 31u);
        int is_ld = v ? (opc & 1) : (opc != 0);
        out->kind        = 1;
        out->rn          = rn;
        out->disp        = (int64_t)imm12 * (int64_t)scale;
        out->scale       = scale;
        out->is_load     = is_ld;
        out->nonbase_use = (!is_ld && !v) ? gp_bit_zr(rt) : 0u;
        return 1;
    }
    /* Single-register unscaled (LDUR/STUR): [29:27]=111, [25:24]=00, bit21=0, [11:10]=00 */
    if ((w & 0x3B200C00u) == 0x38000000u) {
        int size = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int opc  = (int)((w >> 22) & 3u);
        if (!v && size == 3 && opc >= 2) return 0;
        if (!v && size == 2 && opc == 3) return 0;
        if (v && size != 0 && (opc & 2)) return 0;
        int scale = (v && size == 0 && (opc & 2)) ? 16 : (1 << size);
        int imm9  = (int)((w >> 12) & 0x1FFu);
        if (imm9 >= 256) imm9 -= 512;
        int rn    = (int)((w >> 5) & 31u);
        int rt    = (int)(w & 31u);
        int is_ld = v ? (opc & 1) : (opc != 0);
        out->kind        = 1;
        out->rn          = rn;
        out->disp        = (int64_t)imm9;
        out->scale       = scale;
        out->is_load     = is_ld;
        out->nonbase_use = (!is_ld && !v) ? gp_bit_zr(rt) : 0u;
        return 1;
    }
    /* Pair signed-offset (LDP/STP): [29:27]=101, [25:23]=010 */
    if ((w & 0x3B800000u) == 0x29000000u) {
        int opc  = (int)((w >> 30) & 3u);
        int v    = (int)((w >> 26) & 1u);
        int lbit = (int)((w >> 22) & 1u);
        int scale;
        if (!v) {
            if (opc == 0) scale = 4;
            else if (opc == 1 && lbit) scale = 4; /* LDPSW */
            else if (opc == 2) scale = 8;
            else return 0;
        } else {
            if (opc == 0) scale = 4;
            else if (opc == 1) scale = 8;
            else if (opc == 2) scale = 16;
            else return 0;
        }
        int imm7 = (int)((w >> 15) & 0x7Fu);
        if (imm7 >= 64) imm7 -= 128;
        int rn   = (int)((w >> 5) & 31u);
        int rt   = (int)(w & 31u);
        int rt2  = (int)((w >> 10) & 31u);
        out->kind        = 2;
        out->rn          = rn;
        out->disp        = (int64_t)imm7 * (int64_t)scale;
        out->scale       = scale;
        out->is_load     = lbit;
        out->nonbase_use = (!lbit && !v) ? (gp_bit_zr(rt) | gp_bit_zr(rt2)) : 0u;
        return 1;
    }
    return 0;
}

static int a64_rewrite_fold_mem(uint32_t w, const A64FoldMem *m,
                                int new_rn, int64_t new_disp,
                                uint32_t *out_w) {
    if (new_rn < 0 || new_rn > 31) return 0;
    if (m->kind == 1) {
        if (new_disp >= 0 && (new_disp % m->scale) == 0 &&
            (new_disp / m->scale) <= 4095) {
            uint32_t imm12 = (uint32_t)(new_disp / m->scale);
            *out_w = (w & 0xC4C0001Fu)
                   | 0x39000000u
                   | (imm12 << 10)
                   | ((uint32_t)(new_rn & 31) << 5);
            return 1;
        }
        if (new_disp >= -256 && new_disp <= 255) {
            uint32_t imm9 = (uint32_t)(new_disp & 0x1FF);
            *out_w = (w & 0xC4C0001Fu)
                   | 0x38000000u
                   | (imm9 << 12)
                   | ((uint32_t)(new_rn & 31) << 5);
            return 1;
        }
        return 0;
    }
    if (m->kind == 2) {
        if ((new_disp % m->scale) != 0) return 0;
        int64_t q = new_disp / m->scale;
        if (q < -64 || q > 63) return 0;
        *out_w = (w & 0xFFC07C1Fu)
               | (((uint32_t)q & 0x7Fu) << 15)
               | ((uint32_t)(new_rn & 31) << 5);
        return 1;
    }
    return 0;
}

typedef struct {
    uint8_t state; /* 0 = TOP (unvisited), 1 = KNOWN, 2 = BOTTOM */
    int8_t  base;  /* 0..31 (31 = SP) */
    int64_t off;
} A64OffVal;

typedef struct {
    A64OffVal r[31]; /* GP x0..x30 */
} A64OffState;

static void a64_off_state_bottom(A64OffState *s) {
    for (int i = 0; i < 31; i++) {
        s->r[i].state = 2;
        s->r[i].base = -1;
        s->r[i].off = 0;
    }
}

static void a64_off_state_top(A64OffState *s) {
    for (int i = 0; i < 31; i++) {
        s->r[i].state = 0;
        s->r[i].base = -1;
        s->r[i].off = 0;
    }
}

static int a64_off_state_meet(A64OffState *dst, const A64OffState *src) {
    int changed = 0;
    for (int i = 0; i < 31; i++) {
        if (src->r[i].state == 0) continue;
        if (dst->r[i].state == 0) {
            dst->r[i] = src->r[i];
            changed = 1;
        } else if (dst->r[i].state == 1) {
            if (src->r[i].state != 1 ||
                dst->r[i].base != src->r[i].base ||
                dst->r[i].off != src->r[i].off) {
                dst->r[i].state = 2;
                dst->r[i].base = -1;
                dst->r[i].off = 0;
                changed = 1;
            }
        }
    }
    return changed;
}

static void a64_off_invalidate_reg(A64OffState *s, int reg) {
    if (reg >= 0 && reg < 31) {
        s->r[reg].state = 2;
        s->r[reg].base = -1;
        s->r[reg].off = 0;
    }
    for (int k = 0; k < 31; k++) {
        if (s->r[k].state == 1 && s->r[k].base == reg) {
            s->r[k].state = 2;
            s->r[k].base = -1;
            s->r[k].off = 0;
        }
    }
}

static void a64_off_transfer_insn(A64OffState *s, uint32_t w, int is_pinned) {
    int rd = 0, rn = 0, sf = 0;
    int64_t imm = 0;
    if (a64_parse_fold_add_sub(w, &rd, &rn, &imm, &sf)) {
        int ebase = rn;
        int64_t eoff = imm;
        int ok = !is_pinned;
        if (ok && rn < 31 && s->r[rn].state == 1) {
            int64_t sum = 0;
            if (a64_add_i64_ok(s->r[rn].off, imm, &sum)) {
                ebase = s->r[rn].base;
                eoff = sum;
            }
        }
        a64_off_invalidate_reg(s, rd);
        if (ok && ebase != rd) {
            s->r[rd].state = 1;
            s->r[rd].base = (int8_t)ebase;
            s->r[rd].off = eoff;
        }
        return;
    }

    /* Check plain GP 64-bit MOV Xd, Xm (ORR Xd, XZR, Xm) to propagate offsets */
    int mrd = -1, mrm = -1, mis64 = 0;
    if (!is_pinned && a64_parse_gp_mov(w, &mrd, &mrm, &mis64) && mis64 &&
        mrd >= 0 && mrd < 31 && mrm >= 0 && mrm < 31 && mrd != mrm) {
        A64OffVal srcv = s->r[mrm];
        a64_off_invalidate_reg(s, mrd);
        if (srcv.state == 1 && srcv.base != mrd) {
            s->r[mrd] = srcv;
        }
        return;
    }

    A64InsnInfo inf = a64_decode_info(w);
    uint32_t defs = inf.def_gp;
    if (inf.is_barrier) {
        int is_call = ((w & 0xFC000000u) == 0x94000000u ||
                       (w & 0xFFFFFC1Fu) == 0xD63F0000u);
        if (!is_call) {
            a64_off_state_bottom(s);
            return;
        }
    }
    for (int d = 0; d < 32; d++) {
        if (defs & (1u << (unsigned)d))
            a64_off_invalidate_reg(s, d);
    }
}

int a64_fold_mem_offsets(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                         const uint32_t *pinned_offs, size_t npinned,
                         uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) != 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }
    size_t nwords = (fn_end - fn_start) / 4u;
    if (nwords == 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    for (size_t i = 0; i < nwords; i++)
        words[i] = read_word_at(a, fn_start + (uint32_t)(i * 4u));

    uint8_t *pinned = xmalloc(nwords);
    uint8_t *leader = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    /* Partition into basic blocks. */
    size_t nb = 0;
    for (size_t i = 0; i < nwords; i++) {
        if (leader[i]) nb++;
    }
    size_t *bb_start = xmalloc(nb * sizeof(size_t));
    size_t *bb_end   = xmalloc(nb * sizeof(size_t));
    int    *word_bb  = xmalloc(nwords * sizeof(int));
    {
        size_t b = 0;
        for (size_t i = 0; i < nwords; i++) {
            if (leader[i]) {
                if (b > 0) bb_end[b - 1] = i;
                bb_start[b] = i;
                b++;
            }
            word_bb[i] = (int)(b - 1);
        }
        if (nb > 0) bb_end[nb - 1] = nwords;
    }

    /* Map each word index to its branch fixup target label (or -1). */
    int *fix_lbl = xmalloc(nwords * sizeof(int));
    for (size_t i = 0; i < nwords; i++) fix_lbl[i] = -1;
    size_t fx_lo = a64_fixup_lb(a, fn_start), fx_hi = a64_fixup_lb(a, fn_end);
    for (size_t fi = fx_lo; fi < fx_hi; fi++) {
        uint32_t at = a->fixups[fi].at;
        if (at >= fn_start && at < fn_end && ((at - fn_start) & 3u) == 0 &&
            a->fixups[fi].kind != A64_FIX_ADRP &&
            a->fixups[fi].kind != A64_FIX_ADRP_ADD) {
            fix_lbl[(at - fn_start) / 4u] = a->fixups[fi].label;
        }
    }

    /* Build BB successor table (up to 2 successors per block). */
    int (*succ)[2] = xmalloc(nb * sizeof(*succ));
    uint8_t *nsucc = xmalloc(nb);
    uint8_t *exit_kind = xmalloc(nb); /* 0=normal, 1=ret, 2=unknown/ind */
    for (size_t b = 0; b < nb; b++) {
        nsucc[b] = 0;
        exit_kind[b] = 0;
        size_t last = bb_end[b] - 1;
        uint32_t lw = words[last];
        A64InsnInfo inf = a64_decode_info(lw);
        if (inf.is_ret) {
            exit_kind[b] = 1;
            continue;
        }
        if (inf.is_ind_br) {
            exit_kind[b] = 2;
            continue;
        }
        if (inf.is_branch) {
            int L = fix_lbl[last];
            if (L >= 0 && (size_t)L < a->nlabels &&
                a->labels[L].bound &&
                a->labels[L].pos >= fn_start && a->labels[L].pos < fn_end &&
                ((a->labels[L].pos - fn_start) & 3u) == 0) {
                int tb = word_bb[(a->labels[L].pos - fn_start) / 4u];
                succ[b][nsucc[b]++] = tb;
            } else {
                exit_kind[b] = 2;
            }
            if (!inf.is_uncond_branch) {
                if (b + 1 < nb) succ[b][nsucc[b]++] = (int)(b + 1);
                else exit_kind[b] = 2;
            }
        } else {
            if (b + 1 < nb) succ[b][nsucc[b]++] = (int)(b + 1);
            else exit_kind[b] = 2;
        }
    }

    A64OffState *in_st  = xmalloc(nb * sizeof(A64OffState));
    A64OffState *out_st = xmalloc(nb * sizeof(A64OffState));
    uint32_t *live_in_gp   = xmalloc(nb * sizeof(uint32_t));
    uint32_t *live_out_gp  = xmalloc(nb * sizeof(uint32_t));
    uint8_t  *live_in_nzcv = xmalloc(nb);
    uint8_t  *live_out_nzcv = xmalloc(nb);

    int changes = 0;
    size_t ndel = 0;

    for (int iter = 0; iter < 2; iter++) {
        int iter_changes = 0;

        /* 1. Forward available (reg = base + off) dataflow across CFG. */
        for (size_t b = 0; b < nb; b++) {
            a64_off_state_top(&in_st[b]);
            a64_off_state_top(&out_st[b]);
        }
        a64_off_state_bottom(&in_st[0]);

        int max_rounds = (int)nb * 4 + 64;
        int df_conv = 0;
        for (int round = 0; round < max_rounds; round++) {
            int df_ch = 0;
            for (size_t b = 0; b < nb; b++) {
                if (in_st[b].r[0].state == 0) continue; /* unreachable so far */
                A64OffState cur = in_st[b];
                for (size_t i = bb_start[b]; i < bb_end[b]; i++) {
                    if (deleted[i]) continue;
                    a64_off_transfer_insn(&cur, words[i], pinned[i]);
                }
                if (memcmp(&out_st[b], &cur, sizeof(A64OffState)) != 0) {
                    out_st[b] = cur;
                    df_ch = 1;
                }
                for (int s = 0; s < nsucc[b]; s++) {
                    int sb = succ[b][s];
                    if (a64_off_state_meet(&in_st[sb], &out_st[b]))
                        df_ch = 1;
                }
            }
            if (!df_ch) { df_conv = 1; break; }
        }
        if (!df_conv) break;

        /* 2. Rewrite foldable memory operands using converged available offsets. */
        for (size_t b = 0; b < nb; b++) {
            A64OffState cur = in_st[b];
            if (cur.r[0].state == 0) a64_off_state_bottom(&cur);
            for (size_t i = bb_start[b]; i < bb_end[b]; i++) {
                if (deleted[i]) continue;
                A64FoldMem fm;
                if (!pinned[i] && a64_parse_fold_mem(words[i], &fm) &&
                    fm.rn < 31 && cur.r[fm.rn].state == 1) {
                    int64_t ndisp = 0;
                    uint32_t nw = 0;
                    if (a64_add_i64_ok(fm.disp, cur.r[fm.rn].off, &ndisp) &&
                        a64_rewrite_fold_mem(words[i], &fm, cur.r[fm.rn].base,
                                             ndisp, &nw)) {
                        words[i] = nw;
                        changes++;
                        iter_changes++;
                    }
                }
                a64_off_transfer_insn(&cur, words[i], pinned[i]);
            }
        }

        /* 3. Compute exact backward GP + NZCV liveness across CFG. */
        memset(live_in_gp, 0, nb * sizeof(uint32_t));
        memset(live_out_gp, 0, nb * sizeof(uint32_t));
        memset(live_in_nzcv, 0, nb);
        memset(live_out_nzcv, 0, nb);

        int lv_conv = 0;
        for (int round = 0; round < max_rounds; round++) {
            int lv_ch = 0;
            for (size_t bi = nb; bi > 0; bi--) {
                size_t b = bi - 1;
                uint32_t ogp = 0;
                uint8_t onz = 0;
                if (exit_kind[b] == 1) {
                    /* RET: x0..x7 (return regs), x19..x30, SP live-out; NZCV dead. */
                    ogp = 0xFFF800FFu;
                    onz = 0;
                } else if (exit_kind[b] == 2) {
                    ogp = 0xFFFFFFFFu;
                    onz = 1;
                }
                for (int s = 0; s < nsucc[b]; s++) {
                    int sb = succ[b][s];
                    ogp |= live_in_gp[sb];
                    onz |= live_in_nzcv[sb];
                }
                live_out_gp[b] = ogp;
                live_out_nzcv[b] = onz;

                uint32_t gp = ogp;
                uint8_t nz = onz;
                for (size_t ii = bb_end[b]; ii > bb_start[b]; ii--) {
                    size_t i = ii - 1;
                    if (deleted[i]) continue;
                    uint32_t w = words[i];
                    A64InsnInfo inf = a64_decode_info(w);
                    gp = (gp & ~inf.def_gp) | inf.use_gp;
                    int is_call = ((w & 0xFC000000u) == 0x94000000u ||
                                   (w & 0xFFFFFC1Fu) == 0xD63F0000u);
                    if (is_call) {
                        nz = 0; /* calls clobber NZCV and do not read it */
                    } else if (inf.is_barrier) {
                        nz = 1;
                    } else {
                        if (a64_insn_writes_nzcv(w)) nz = 0;
                        if (a64_insn_reads_nzcv(w, NULL, NULL)) nz = 1;
                    }
                }
                if (gp != live_in_gp[b] || nz != live_in_nzcv[b]) {
                    live_in_gp[b] = gp;
                    live_in_nzcv[b] = nz;
                    lv_ch = 1;
                }
            }
            if (!lv_ch) { lv_conv = 1; break; }
        }
        if (!lv_conv) break;

        /* 4. Handle intra-BB in-place (rd == rn) ADD/SUB when all uses before
         *    redef/death are foldable mem ops and the def itself becomes dead. */
        for (size_t b = 0; b < nb; b++) {
            for (size_t i = bb_start[b]; i < bb_end[b]; i++) {
                if (deleted[i] || pinned[i]) continue;
                int rd = 0, rn = 0, sf = 0;
                int64_t imm = 0;
                if (!a64_parse_fold_add_sub(words[i], &rd, &rn, &imm, &sf))
                    continue;
                if (rd != rn) continue;

                /* Check NZCV liveness right after instruction i if sf==1. */
                if (sf) {
                    int nz_live = -1;
                    for (size_t k = i + 1; k < bb_end[b]; k++) {
                        if (deleted[k]) continue;
                        uint32_t wk = words[k];
                        A64InsnInfo ik = a64_decode_info(wk);
                        int is_call = ((wk & 0xFC000000u) == 0x94000000u ||
                                       (wk & 0xFFFFFC1Fu) == 0xD63F0000u);
                        if (is_call) { nz_live = 0; break; }
                        if (ik.is_barrier) { nz_live = 1; break; }
                        if (a64_insn_reads_nzcv(wk, NULL, NULL)) { nz_live = 1; break; }
                        if (a64_insn_writes_nzcv(wk)) { nz_live = 0; break; }
                    }
                    if (nz_live < 0) nz_live = live_out_nzcv[b];
                    if (nz_live) continue;
                }

                uint32_t rbit = 1u << (unsigned)rd;
                size_t fold_idx[32];
                uint32_t fold_w[32];
                int nfold = 0;
                int ok = 1;
                int dead = 0;

                for (size_t j = i + 1; j < bb_end[b]; j++) {
                    if (deleted[j]) continue;
                    uint32_t wj = words[j];
                    A64InsnInfo ij = a64_decode_info(wj);
                    int uses_r = (ij.use_gp & rbit) != 0;
                    int defs_r = (ij.def_gp & rbit) != 0;
                    if (uses_r) {
                        A64FoldMem fm;
                        int64_t ndisp = 0;
                        uint32_t nw = 0;
                        if (pinned[j] || nfold >= 32 ||
                            !a64_parse_fold_mem(wj, &fm) ||
                            fm.rn != rd ||
                            (fm.nonbase_use & rbit) != 0 ||
                            !a64_add_i64_ok(fm.disp, imm, &ndisp) ||
                            !a64_rewrite_fold_mem(wj, &fm, rd, ndisp, &nw)) {
                            ok = 0;
                            break;
                        }
                        fold_idx[nfold] = j;
                        fold_w[nfold] = nw;
                        nfold++;
                    }
                    if (defs_r) {
                        dead = 1;
                        break;
                    }
                    if (ij.is_barrier) { ok = 0; break; }
                }
                if (!dead) {
                    if ((live_out_gp[b] & rbit) != 0) ok = 0;
                    else dead = 1;
                }
                if (ok && dead && nfold > 0) {
                    for (int k = 0; k < nfold; k++)
                        words[fold_idx[k]] = fold_w[k];
                    deleted[i] = 1;
                    ndel++;
                    changes += nfold + 1;
                    iter_changes += nfold + 1;
                }
            }
        }

        /* 5. Eliminate dead ADD/SUB/ADDS/SUBS offset defs using backward liveness. */
        for (size_t b = 0; b < nb; b++) {
            uint32_t gp = live_out_gp[b];
            uint8_t nz = live_out_nzcv[b];
            for (size_t ii = bb_end[b]; ii > bb_start[b]; ii--) {
                size_t i = ii - 1;
                if (deleted[i]) continue;
                uint32_t w = words[i];
                int rd = 0, rn = 0, sf = 0;
                int64_t imm = 0;
                if (!pinned[i] &&
                    a64_parse_fold_add_sub(w, &rd, &rn, &imm, &sf)) {
                    if ((gp & (1u << (unsigned)rd)) == 0 && (!sf || !nz)) {
                        deleted[i] = 1;
                        ndel++;
                        changes++;
                        iter_changes++;
                        continue;
                    }
                }
                A64InsnInfo inf = a64_decode_info(w);
                gp = (gp & ~inf.def_gp) | inf.use_gp;
                int is_call = ((w & 0xFC000000u) == 0x94000000u ||
                               (w & 0xFFFFFC1Fu) == 0xD63F0000u);
                if (is_call) {
                    nz = 0;
                } else if (inf.is_barrier) {
                    nz = 1;
                } else {
                    if (a64_insn_writes_nzcv(w)) nz = 0;
                    if (a64_insn_reads_nzcv(w, NULL, NULL)) nz = 1;
                }
            }
        }

        if (iter_changes == 0) break;
    }

    if (ndel > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else {
        if (changes > 0) {
            for (size_t i = 0; i < nwords; i++)
                write_word_at(a, fn_start + (uint32_t)(i * 4u), words[i]);
        }
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(live_out_nzcv);
    free(live_in_nzcv);
    free(live_out_gp);
    free(live_in_gp);
    free(out_st);
    free(in_st);
    free(exit_kind);
    free(nsucc);
    free(succ);
    free(fix_lbl);
    free(word_bb);
    free(bb_end);
    free(bb_start);
    free(deleted);
    free(leader);
    free(pinned);
    free(words);
    return changes;
}

/* ================================================================== */
/* Post-emission GCC -fschedule-fusion pass (ARM64 LDP/STP pairing)   */
/* ================================================================== */

typedef struct {
    int is_load;
    int width;     /* 4 or 8 */
    int rn;        /* 0..31 (31 = SP) */
    int rt;        /* 0..31 (31 = XZR/WZR) */
    int off;       /* byte offset >= 0 */
} A64UimmMem;

static int a64_parse_uimm_gp_mem(uint32_t w, A64UimmMem *out) {
    uint32_t top = w & 0xFFC00000u;
    if (top == 0xF9400000u) {
        out->is_load = 1; out->width = 8;
    } else if (top == 0xF9000000u) {
        out->is_load = 0; out->width = 8;
    } else if (top == 0xB9400000u) {
        out->is_load = 1; out->width = 4;
    } else if (top == 0xB9000000u) {
        out->is_load = 0; out->width = 4;
    } else {
        return 0;
    }
    out->rn = (int)((w >> 5) & 31u);
    out->rt = (int)(w & 31u);
    out->off = (int)(((w >> 10) & 0xFFFu) * (uint32_t)out->width);
    return 1;
}

/* Classify memory side-effects of an A64 instruction:
 * 0 = non-memory, 1 = load, 2 = store, 3 = barrier/unknown. */
static int a64_insn_mem_kind(uint32_t w, const A64InsnInfo *inf) {
    if (inf->is_barrier) return 3;
    if ((w & 0x3B000000u) == 0x39000000u ||
        (w & 0x3B200000u) == 0x38000000u ||
        (w & 0x3B200C00u) == 0x38200800u) {
        int v = (int)((w >> 26) & 1u);
        int opc = (int)((w >> 22) & 3u);
        if (opc == 0 || (v && opc == 2)) return 2;
        return 1;
    }
    if ((w & 0x3A000000u) == 0x28000000u) {
        int lbit = (int)((w >> 22) & 1u);
        return lbit ? 1 : 2;
    }
    return 0;
}

static uint32_t a64_encode_pair_offset(int is_load, int width,
                                       int rt1, int rt2, int rn, int off) {
    uint32_t base;
    int scaled;
    if (width == 8) {
        base = is_load ? 0xA9400000u : 0xA9000000u;
        scaled = off / 8;
    } else {
        base = is_load ? 0x29400000u : 0x29000000u;
        scaled = off / 4;
    }
    return base
        | (uint32_t)((scaled & 0x7F) << 15)
        | (uint32_t)((rt2 & 31) << 10)
        | (uint32_t)((rn & 31) << 5)
        | (uint32_t)(rt1 & 31);
}

int a64_schedule_fusion(A64Asm *a, uint32_t fn_start, uint32_t fn_end,
                        const uint32_t *pinned_offs, size_t npinned,
                        uint32_t *out_remap) {
    if (!a || fn_end <= fn_start || ((fn_end - fn_start) & 3u) != 0) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }
    size_t nwords = (fn_end - fn_start) / 4u;
    if (nwords < 2) {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
        return 0;
    }

    uint32_t *words = xmalloc(nwords * sizeof(uint32_t));
    for (size_t i = 0; i < nwords; i++)
        words[i] = read_word_at(a, fn_start + (uint32_t)(i * 4u));

    uint8_t *pinned = xmalloc(nwords);
    uint8_t *leader = xmalloc(nwords);
    uint8_t *deleted = xmalloc(nwords);
    memset(deleted, 0, nwords);
    a64_mark_pinned_and_leaders(a, fn_start, fn_end, words, nwords,
                                pinned_offs, npinned, pinned, leader);

    int changes = 0;
    size_t ndel = 0;

    size_t bs = 0;
    while (bs < nwords) {
        size_t be = bs + 1;
        while (be < nwords && !leader[be]) be++;

        for (size_t i = bs; i < be; i++) {
            if (deleted[i] || pinned[i]) continue;
            A64UimmMem mi;
            if (!a64_parse_uimm_gp_mem(words[i], &mi)) continue;
            if (mi.is_load && (mi.rt == 31 || mi.rt == mi.rn)) continue;

            size_t limit = (i + 16 < be) ? (i + 16) : be;
            for (size_t j = i + 1; j < limit; j++) {
                if (deleted[j]) continue;
                if (pinned[j]) break;

                A64UimmMem mj;
                if (a64_parse_uimm_gp_mem(words[j], &mj) &&
                    mj.is_load == mi.is_load &&
                    mj.width == mi.width &&
                    mj.rn == mi.rn &&
                    (mj.off == mi.off + mi.width || mi.off == mj.off + mi.width)) {
                    int min_off = (mi.off < mj.off) ? mi.off : mj.off;
                    int max_pair_off = (mi.width == 8) ? 504 : 252;
                    int rt1 = (mi.off < mj.off) ? mi.rt : mj.rt;
                    int rt2 = (mi.off < mj.off) ? mj.rt : mi.rt;
                    int pair_ok = (min_off >= 0 && min_off <= max_pair_off);
                    if (mi.is_load && (rt1 == rt2 || rt1 == 31 || rt2 == 31))
                        pair_ok = 0;

                    if (pair_ok) {
                        /* Check if we can hoist j to i, or sink i to j. */
                        int can_hoist_j = 1;
                        int can_sink_i = 1;
                        for (size_t k = i + 1; k < j; k++) {
                            if (deleted[k]) continue;
                            if (pinned[k]) { can_hoist_j = can_sink_i = 0; break; }
                            A64InsnInfo inf = a64_decode_info(words[k]);
                            if (inf.is_branch || inf.is_ret || inf.is_ind_br ||
                                inf.is_barrier) {
                                can_hoist_j = can_sink_i = 0;
                                break;
                            }
                            if ((inf.def_gp & gp_bit_sp(mi.rn)) != 0) {
                                can_hoist_j = can_sink_i = 0;
                                break;
                            }
                            int mk = a64_insn_mem_kind(words[k], &inf);
                            if (mi.is_load) {
                                if (mk == 2 || mk == 3) {
                                    can_hoist_j = can_sink_i = 0;
                                    break;
                                }
                                if (((inf.use_gp | inf.def_gp) & gp_bit_zr(mj.rt)) != 0)
                                    can_hoist_j = 0;
                                if (((inf.use_gp | inf.def_gp) & gp_bit_zr(mi.rt)) != 0)
                                    can_sink_i = 0;
                            } else {
                                if (mk != 0) {
                                    can_hoist_j = can_sink_i = 0;
                                    break;
                                }
                                if ((inf.def_gp & gp_bit_zr(mj.rt)) != 0)
                                    can_hoist_j = 0;
                                if ((inf.def_gp & gp_bit_zr(mi.rt)) != 0)
                                    can_sink_i = 0;
                            }
                        }
                        if (can_hoist_j || can_sink_i) {
                            uint32_t pw = a64_encode_pair_offset(
                                mi.is_load, mi.width, rt1, rt2, mi.rn, min_off);
                            if (can_hoist_j) {
                                words[i] = pw;
                                deleted[j] = 1;
                            } else {
                                deleted[i] = 1;
                                words[j] = pw;
                            }
                            ndel++;
                            changes++;
                            break;
                        }
                    }
                }

                /* Stop scanning past control-flow, barriers, or base clobber. */
                A64InsnInfo jinf = a64_decode_info(words[j]);
                if (jinf.is_branch || jinf.is_ret || jinf.is_ind_br ||
                    jinf.is_barrier || (jinf.def_gp & gp_bit_sp(mi.rn)) != 0)
                    break;
            }
        }
        bs = be;
    }

    if (ndel > 0) {
        a64_compact_words(a, fn_start, fn_end, words, deleted, nwords,
                          out_remap);
    } else {
        a64_init_identity_remap(fn_start, fn_end, out_remap);
    }

    free(deleted);
    free(leader);
    free(pinned);
    free(words);
    return changes;
}
