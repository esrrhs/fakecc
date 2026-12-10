#include "fakecc/codegen.h"
#include "fakecc/cg64.h"
#include "fakecc/common.h"
#include "fakecc/debug.h"
#include "fakecc/emit.h"
#include "fakecc/ir.h"
#include "fakecc/regalloc.h"
#include "fakecc/target.h"
#include "fakecc/ast.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fakecc/iasm.h"

/* ================================================================== */
/* x86-64 machine-code emission primitives                             */
/* ================================================================== */

/* Spill-slot forward: after store_spill r → slot, r still holds the value
 * until r is overwritten or the slot is stored again.  Multi-slot so a
 * later store to another spill home does not drop an earlier forward.
 * emit_byte still clears when !hold (safety net); helpers that write a GP
 * dest hold across their own bytes then clobber only that dest. */
#define SPILL_FWD_MAX 8
static struct { int reg; int off; } spill_fwd[SPILL_FWD_MAX];
static int spill_fwd_n = 0;
static int spill_fwd_hold = 0;
static int last_mov_dst = -1, last_mov_src = -1, last_mov_hold = 0;
static size_t last_mov_at = 0;
static int trunc_fwd_v = -1, trunc_fwd_reg = -1;

static void spill_fwd_clear(void) {
    if (!spill_fwd_hold) spill_fwd_n = 0;
    if (!last_mov_hold) last_mov_dst = -1;
}

static void spill_fwd_clobber(int reg) {
    if (reg < 0 || spill_fwd_n <= 0) return;
    int w = 0;
    for (int i = 0; i < spill_fwd_n; i++) {
        if (spill_fwd[i].reg != reg)
            spill_fwd[w++] = spill_fwd[i];
    }
    spill_fwd_n = w;
}

static void spill_fwd_note_store(int reg, int off) {
    for (int i = 0; i < spill_fwd_n; i++) {
        if (spill_fwd[i].off == off) {
            spill_fwd[i].reg = reg;
            return;
        }
    }
    if (spill_fwd_n < SPILL_FWD_MAX) {
        spill_fwd[spill_fwd_n].reg = reg;
        spill_fwd[spill_fwd_n].off = off;
        spill_fwd_n++;
    } else {
        /* Drop oldest; keep room for the new home. */
        for (int i = 1; i < SPILL_FWD_MAX; i++)
            spill_fwd[i - 1] = spill_fwd[i];
        spill_fwd[SPILL_FWD_MAX - 1].reg = reg;
        spill_fwd[SPILL_FWD_MAX - 1].off = off;
    }
}

static int spill_fwd_find(int off) {
    for (int i = 0; i < spill_fwd_n; i++) {
        if (spill_fwd[i].off == off)
            return spill_fwd[i].reg;
    }
    return -1;
}

/* Hold emit_byte's clear across a GP write, then drop forwards for dst. */
static int spill_fwd_begin_dst(int dst) {
    (void)dst;
    int saved = spill_fwd_hold;
    if (spill_fwd_n > 0) spill_fwd_hold = 1;
    return saved;
}

static void spill_fwd_end_dst(int saved, int dst) {
    spill_fwd_hold = saved;
    spill_fwd_clobber(dst);
}

/* Hold across a flags-only / memory-only emit that does not write a GP. */
static int spill_fwd_begin_keep(void) {
    int saved = spill_fwd_hold;
    if (spill_fwd_n > 0) spill_fwd_hold = 1;
    return saved;
}

static void spill_fwd_end_keep(int saved) {
    spill_fwd_hold = saved;
}

static void emit_byte(Buffer *b, uint8_t val) {
    spill_fwd_clear();
    buffer_putc(b, val);
}

static void emit_int32(Buffer *b, int32_t val) {
    spill_fwd_clear();
    buffer_put_u32(b, (uint32_t)val);
}


/* Emit a ModRM byte: (mod << 6) | (reg << 3) | rm — uses low 3 bits.
 * REX.R and REX.B (bit 3 of reg / rm) must be encoded in the preceding
 * REX prefix by callers via emit_rex_wrb(). */
static void emit_modrm(Buffer *b, int mod, int reg, int rm) {
    emit_byte(b, (uint8_t)(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7)));
}
static void emit_modrm_disp(Buffer *b, int reg_field, int base, int off);
static int frame_addr_off(int rbp_off);
static void frame_base_off(int *base, int *off);
static void emit_modrm_indirect(Buffer *b, int reg_field, int base);
/* Code model: 0 = small (default), 1 = kernel (higher-half / -2GiB). */
static int g_code_model_kernel = 0;
static int g_codegen_o1_mode = 0;

void codegen_set_code_model(int kernel) {
    g_code_model_kernel = kernel ? 1 : 0;
}

int codegen_code_model_is_kernel(void) {
    return g_code_model_kernel;
}

void codegen_set_o1_mode(int on) {
    g_codegen_o1_mode = on ? 1 : 0;
}


static void ensure_reg(Buffer *b, int v, int dst_reg, const RAResult *ra);

/* Emit REX prefix: 0x40 | (W<<3) | (R<<2) | (X<<1) | B.
 * R comes from the top bit of the ModRM.reg field's register.
 * B comes from the top bit of the ModRM.rm  field's register (or the
 * opcode-embedded register).
 * For 64-bit operations always pass W=1. */
static void emit_rex_wrb(Buffer *b, int w, int r_reg, int rm_reg) {
    int R = (r_reg >> 3) & 1;
    int B = (rm_reg >> 3) & 1;
    emit_byte(b, (uint8_t)(0x40 | (w << 3) | (R << 2) | B));
}

/* Compat shim — legacy call sites that already handle no-high-reg cases.
 * Prefer emit_rex_wrb for new code. */
static void emit_rex_w(Buffer *b) { emit_byte(b, 0x48); }

/* mov %src, %dst   →  REX 89 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_mov_rr(Buffer *b, int dst, int src) {
    if (dst == src) return;
    if (last_mov_dst == dst && last_mov_src == src) return;
    if (trunc_fwd_reg == dst) trunc_fwd_v = -1;
    last_mov_at = b->len;
    last_mov_hold = 1;
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x89);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
    /* Pure copy: retarget spill forwards from src to dst so a later
     * clobber of src (common after store+copy) keeps the forward. */
    for (int i = 0; i < spill_fwd_n; i++) {
        if (spill_fwd[i].reg == src)
            spill_fwd[i].reg = dst;
    }
    last_mov_hold = 0;
    last_mov_dst = dst;
    last_mov_src = src;
}

/* mov A,B ; mov Bl, mem  →  mov Al, mem when the mov is still the last
 * emitted instruction (ADDR between TRUNC and STORE was folded into the
 * store addressing mode). Safer than widening IR-level trunc_fwd across
 * non-adjacent ops. */
static int peep_narrow_store_src(Buffer *b, int src, int width) {
    if ((width != 1 && width != 2) || last_mov_dst < 0 || src != last_mov_dst
        || last_mov_src < 0 || last_mov_src == src)
        return src;
    if (last_mov_at <= b->len)
        b->len = last_mov_at;
    /* Rewinding the mov undoes its clobber/retarget; drop forwards rather
     * than try to reconstruct the pre-mov table. */
    spill_fwd_hold = 0;
    spill_fwd_n = 0;
    src = last_mov_src;
    last_mov_dst = -1;
    last_mov_src = -1;
    return src;
}

/* add %src, %dst  →  REX 01 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_add_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x01);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* sub %src, %dst  →  REX 29 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_sub_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x29);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* imul %src, %dst →  REX 0F AF [ModRM: reg=dst, rm=src, mod=11] */
static void emit_imul_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xAF);
    emit_modrm(b, 3, dst, src);
    spill_fwd_end_dst(sf, dst);
}

/* mov $imm32, %dst */
static void emit_mov_imm(Buffer *b, int dst_reg, int32_t imm) {
    int sf = spill_fwd_begin_dst(dst_reg);
    emit_rex_wrb(b, 1, 0, dst_reg);
    emit_byte(b, 0xC7);
    emit_modrm(b, 3, 0, dst_reg);
    emit_int32(b, imm);
    spill_fwd_end_dst(sf, dst_reg);
}

/* movabs $imm64, %dst  →  REX.W B8+rd imm64.  The imm32 form sign-extends,
 * so anything outside int32 (a large unsigned int, any wide long constant)
 * has to go through this. */
static void emit_mov_imm64(Buffer *b, int dst_reg, int64_t imm) {
    if (imm == (int64_t)(int32_t)imm) {
        emit_mov_imm(b, dst_reg, (int32_t)imm);
        return;
    }
    int sf = spill_fwd_begin_dst(dst_reg);
    emit_rex_wrb(b, 1, 0, dst_reg);
    emit_byte(b, (uint8_t)(0xB8 + (dst_reg & 7)));
    for (int i = 0; i < 8; i++)
        emit_byte(b, (uint8_t)(imm >> (i * 8)));
    spill_fwd_end_dst(sf, dst_reg);
}

/* and %src, %dst  →  REX 21 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_and_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x21);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* or %src, %dst  →  REX 09 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_or_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x09);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* xor %src, %dst  →  REX 31 [ModRM: reg=src, rm=dst, mod=11] */
static void emit_bitxor_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, src, dst);
    emit_byte(b, 0x31);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* REX only when W is set or a high register is used.  gcc -O0 32-bit ops
 * on eax/ecx have no prefix (`addl %edx, %eax`). */
static void emit_rex_if(Buffer *b, int w, int r_reg, int index, int rm_reg) {
    int R = (r_reg >> 3) & 1;
    int X = (index >> 3) & 1;
    int B = (rm_reg >> 3) & 1;
    if (w || R || X || B)
        emit_byte(b, (uint8_t)(0x40 | (w << 3) | (R << 2) | (X << 1) | B));
}

static int alu_w64(int width) { return width >= 8 ? 1 : 0; }

/* movl %src, %dst — 32-bit, zero-extends; REX for r8-r15. */
static void emit_movl_rr(Buffer *b, int dst, int src) {
    if (dst == src) return;
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, 0, src, 0, dst);
    emit_byte(b, 0x89);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}


/* rol %cl, %dst — rotate through the native width, not a 64-bit shl/shr pair.
 * width 4 uses the 32-bit encoding so bits wrap at 32 (REX.W would wrap at 64). */
static void emit_rol_rcx(Buffer *b, int dst, int width) {
    int sf = spill_fwd_begin_dst(dst);
    if (width == 1) {
        uint8_t rex = 0x40 | ((dst & 8) >> 3);
        emit_byte(b, rex);
        emit_byte(b, 0xD2);
        emit_modrm(b, 3, 0, dst); /* /0 = ROL r/m8 */
        spill_fwd_end_dst(sf, dst);
        return;
    }
    if (width == 2) emit_byte(b, 0x66);
    int w64 = alu_w64(width);
    emit_rex_if(b, w64, 0, 0, dst);
    emit_byte(b, 0xD3);
    emit_modrm(b, 3, 0, dst); /* /0 = ROL */
    spill_fwd_end_dst(sf, dst);
}

/* Group-1 ALU: add/or/and/sub/xor r/m, r.  op is the primary opcode
 * (0x01 add, 0x09 or, 0x21 and, 0x29 sub, 0x31 xor). */
static void emit_arith_rr_w(Buffer *b, uint8_t op, int dst, int src, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), src, 0, dst);
    emit_byte(b, op);
    emit_modrm(b, 3, src, dst);
    spill_fwd_end_dst(sf, dst);
}

/* Group-1 ALU with sign-extended imm8 or imm32.  ext is the /digit
 * (0 add, 1 or, 4 and, 5 sub, 6 xor).
 * XOR/OR with an imm whose bits 8.. are clear is equivalent on the low
 * byte alone (high bits unchanged), so emit xorb/orb like gcc -O1.  AND
 * must not use the byte form — it would clear bits 8+. */
static void emit_arith_imm_w(Buffer *b, int ext, int dst, int32_t imm, int width) {
    int sf = spill_fwd_begin_dst(dst);
    if ((ext == 6 || ext == 1) && width >= 4
        && (uint32_t)imm <= 0xffu) {
        /* 0x80 /ext ib on the low byte of dst. */
        if (dst >= 8)
            emit_rex_if(b, 0, 0, 0, dst);      /* REX.B for r8b.. */
        else if (dst >= 4)
            emit_byte(b, 0x40);                 /* REX for sil/dil/bpl/spl */
        emit_byte(b, 0x80);
        emit_modrm(b, 3, ext, dst);
        emit_byte(b, (uint8_t)imm);
        spill_fwd_end_dst(sf, dst);
        return;
    }
    emit_rex_if(b, alu_w64(width), 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_modrm(b, 3, ext, dst);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_modrm(b, 3, ext, dst);
        emit_int32(b, imm);
    }
    spill_fwd_end_dst(sf, dst);
}

static void emit_imul_rr_w(Buffer *b, int dst, int src, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), dst, 0, src);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xAF);
    emit_modrm(b, 3, dst, src);
    spill_fwd_end_dst(sf, dst);
}

static void emit_imul_rri_w(Buffer *b, int dst, int src, int32_t imm, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), dst, 0, src);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x6B);
        emit_modrm(b, 3, dst, src);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x69);
        emit_modrm(b, 3, dst, src);
        emit_int32(b, imm);
    }
    spill_fwd_end_dst(sf, dst);
}

static void emit_imul_imm_w(Buffer *b, int dst, int32_t imm, int width) {
    emit_imul_rri_w(b, dst, dst, imm, width);
}

static void emit_unary_f7_w(Buffer *b, int ext, int dst, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), 0, 0, dst);
    emit_byte(b, 0xF7);
    emit_modrm(b, 3, ext, dst);
    spill_fwd_end_dst(sf, dst);
}

/* Shift/rotate r/m, %cl.  ext: 0 rol, 4 shl, 5 shr, 7 sar. */
static void emit_shift_cl_w(Buffer *b, int ext, int dst, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), 0, 0, dst);
    emit_byte(b, 0xD3);
    emit_modrm(b, 3, ext, dst);
    spill_fwd_end_dst(sf, dst);
}

static void emit_shift_imm_w(Buffer *b, int ext, int dst, int imm, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), 0, 0, dst);
    int mask = alu_w64(width) ? 63 : 31;
    imm &= mask;
    if (imm == 1) {
        emit_byte(b, 0xD1);
        emit_modrm(b, 3, ext, dst);
    } else {
        emit_byte(b, 0xC1);
        emit_modrm(b, 3, ext, dst);
        emit_byte(b, (uint8_t)imm);
    }
    spill_fwd_end_dst(sf, dst);
}

static void emit_cmp_rr_w(Buffer *b, int dst, int src, int width) {
    emit_rex_if(b, alu_w64(width), src, 0, dst);
    emit_byte(b, 0x39);
    emit_modrm(b, 3, src, dst);
}

/* CMP r, [base+off]: flags are reg - mem.  gcc -O0 leaves the other
 * operand in its frame slot instead of loading it into a scratch. */
static void emit_cmp_r_disp(Buffer *b, int reg, int base, int off, int width) {
    frame_base_off(&base, &off);
    emit_rex_if(b, alu_w64(width), reg, 0, base);
    emit_byte(b, 0x3B);
    emit_modrm_disp(b, reg, base, off);
}

/* CMP [base+off], r: flags are mem - reg. */
static void emit_cmp_disp_r(Buffer *b, int base, int off, int reg, int width) {
    frame_base_off(&base, &off);
    emit_rex_if(b, alu_w64(width), reg, 0, base);
    emit_byte(b, 0x39);
    emit_modrm_disp(b, reg, base, off);
}

static void emit_cmp_imm_w(Buffer *b, int dst, int32_t imm, int width) {
    emit_rex_if(b, alu_w64(width), 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_modrm(b, 3, 7, dst);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_modrm(b, 3, 7, dst);
        emit_int32(b, imm);
    }
}

static void emit_test_r_w(Buffer *b, int r, int width) {
    emit_rex_if(b, alu_w64(width), r, 0, r);
    emit_byte(b, 0x85);
    emit_modrm(b, 3, r, r);
}

static void emit_test_imm_w(Buffer *b, int r, int32_t imm, int width) {
    /* gcc compare-elim: `testb $1, %reg` for the common odd/even mask.
     * Restrict to legacy low-byte regs (al/cl/dl/bl) — no REX.B/SIL/DIL. */
    if (width >= 4 && imm == 1
        && (r == REG_RAX || r == REG_RCX || r == REG_RDX || r == REG_RBX)) {
        emit_byte(b, 0xF6);
        emit_modrm(b, 3, 0, r);
        emit_byte(b, 1);
        return;
    }
    emit_rex_if(b, alu_w64(width), 0, 0, r);
    emit_byte(b, 0xF7);
    emit_modrm(b, 3, 0, r);
    emit_int32(b, imm);
}

static void emit_cmov_rr_w(Buffer *b, uint8_t cc, int dst, int src, int width) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, alu_w64(width), dst, 0, src);
    emit_byte(b, 0x0F);
    emit_byte(b, (uint8_t)(0x40 | (cc & 0x0F)));
    emit_modrm(b, 3, dst, src);
    spill_fwd_end_dst(sf, dst);
}

/* movl $imm32, %dst — 5 bytes, zero-extends to 64.  gcc -O0 form for int. */
static void emit_mov_imm32(Buffer *b, int dst, int32_t imm) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, 0, 0, 0, dst);
    emit_byte(b, (uint8_t)(0xB8 + (dst & 7)));
    emit_int32(b, imm);
    spill_fwd_end_dst(sf, dst);
}

/* cqto */
static void emit_cqto(Buffer *b) {
    int sf = spill_fwd_begin_dst(REG_RDX);
    emit_rex_w(b); emit_byte(b, 0x99);
    spill_fwd_end_dst(sf, REG_RDX);
}

/* idiv %rcx */
static void emit_idiv_rcx(Buffer *b) {
    int sf = spill_fwd_begin_dst(REG_RAX);
    emit_rex_w(b);
    emit_byte(b, 0xF7);
    emit_byte(b, 0xF9);
    spill_fwd_end_dst(sf, REG_RAX);
    spill_fwd_clobber(REG_RDX);
}

/* cmp $imm32, %reg  →  REX 81 [ModRM: /7, mod=11, rm=reg] imm32 */
static void emit_cmp_imm32(Buffer *b, int reg, int32_t imm) {
    int sfk = spill_fwd_begin_keep();
    emit_rex_wrb(b, 1, 0, reg);
    emit_byte(b, 0x81);
    emit_modrm(b, 3, 7, reg);
    emit_int32(b, imm);
    spill_fwd_end_keep(sfk);
}

/* add $imm32, %reg  →  REX 81 [ModRM: /0, mod=11, rm=reg] imm32 */
static void emit_add_imm32(Buffer *b, int reg, int32_t imm) {
    int sf = spill_fwd_begin_dst(reg);
    emit_rex_wrb(b, 1, 0, reg);
    emit_byte(b, 0x81);
    emit_modrm(b, 3, 0, reg);
    emit_int32(b, imm);
    spill_fwd_end_dst(sf, reg);
}

/* Emit `movq %fs:0, %dst` — load the thread pointer from %fs segment base.
 * Encoding: 64 (FS override) REX.W 8B ModRM(mod=00,reg=dst,rm=4) SIB(00,4,5) 00000000.
 * This is the standard way to read the TP on x86-64 Linux (glibc convention:
 * %fs:0 holds a pointer to the DTV/thread structure whose base is the TP). */
static void emit_mov_fs0_reg(Buffer *b, int dst) {
    emit_byte(b, 0x64);                  /* %fs segment override */
    emit_rex_wrb(b, 1, dst, 0);          /* REX.W [REX.R if dst>=8] */
    emit_byte(b, 0x8B);                  /* MOV r64, r/m64 */
    emit_modrm(b, 0, dst & 7, 4);        /* mod=00 reg=dst rm=4 (SIB follows) */
    emit_byte(b, 0x25);                  /* SIB: scale=00 index=4 base=5 → [disp32] */
    emit_int32(b, 0);                    /* disp32 = 0 → %fs:0 */
}


/* Emit `mov/movzx dst, %fs:disp32` and return the disp32 patch offset.
 * Caller records R_X86_64_TPOFF32.  Width 1/2/4/8; unsigned governs zx vs sx
 * for narrow loads (same convention as emit_load_disp). */
static size_t emit_load_fs_tpoff(Buffer *b, int dst, int width, int is_unsigned) {
    emit_byte(b, 0x64); /* %fs */
    if (width == 8) {
        emit_rex_wrb(b, 1, dst, 0);
        emit_byte(b, 0x8B);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, 0x25);
    } else if (width == 4) {
        if (dst >= 8) emit_byte(b, 0x44); /* REX.R */
        emit_byte(b, 0x8B);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, 0x25);
    } else if (width == 2) {
        /* No 0x66: movzx/movsx r32, r/m16 already fix the mem size; a 66
         * prefix would shrink the dest to 16-bit and leave high garbage. */
        if (is_unsigned) {
            if (dst >= 8) emit_byte(b, 0x44);
            emit_byte(b, 0x0F); emit_byte(b, 0xB7); /* movzx r32, r/m16 */
            emit_modrm(b, 0, dst & 7, 4);
            emit_byte(b, 0x25);
        } else {
            if (dst >= 8) emit_byte(b, 0x44);
            emit_byte(b, 0x0F); emit_byte(b, 0xBF); /* movsx r32, r/m16 */
            emit_modrm(b, 0, dst & 7, 4);
            emit_byte(b, 0x25);
        }
    } else { /* width == 1 */
        if (is_unsigned) {
            if (dst >= 8) emit_byte(b, 0x44);
            emit_byte(b, 0x0F); emit_byte(b, 0xB6); /* movzx r32, r/m8 */
            emit_modrm(b, 0, dst & 7, 4);
            emit_byte(b, 0x25);
        } else {
            if (dst >= 8) emit_byte(b, 0x44);
            emit_byte(b, 0x0F); emit_byte(b, 0xBE); /* movsx */
            emit_modrm(b, 0, dst & 7, 4);
            emit_byte(b, 0x25);
        }
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Emit `mov %fs:disp32, src` (width 1/4/8; width 2 uses 66 prefix).
 * Returns disp32 patch offset for R_X86_64_TPOFF32. */
static size_t emit_store_fs_tpoff(Buffer *b, int src, int width) {
    emit_byte(b, 0x64); /* %fs */
    if (width == 8) {
        emit_rex_wrb(b, 1, src, 0);
        emit_byte(b, 0x89);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, 0x25);
    } else if (width == 4) {
        if (src >= 8) emit_byte(b, 0x44);
        emit_byte(b, 0x89);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, 0x25);
    } else if (width == 2) {
        emit_byte(b, 0x66);
        if (src >= 8) emit_byte(b, 0x44);
        emit_byte(b, 0x89);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, 0x25);
    } else {
        /* byte: REX if src is sil/dil/bpl/spl or high reg */
        if (src >= 4) {
            int rex = 0x40;
            if (src >= 8) rex |= 0x04;
            emit_byte(b, rex);
        }
        emit_byte(b, 0x88);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, 0x25);
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Emit `movl $imm32, %fs:disp32`; returns disp32 patch (imm follows). */
static size_t emit_store_imm32_fs_tpoff(Buffer *b, int32_t imm) {
    emit_byte(b, 0x64);
    emit_byte(b, 0xC7);
    emit_modrm(b, 0, 0, 4);
    emit_byte(b, 0x25);
    size_t patch = b->len;
    emit_int32(b, 0);
    emit_int32(b, imm);
    return patch;
}

/* Emit `movq %gs:0x58, %dst` — load the ThreadLocalStoragePointer from Win64 TEB.
 * Encoding: 65 (GS override) REX.W 8B ModRM(mod=00,reg=dst,rm=4) SIB(00,4,5) 0x00000058. */
static void emit_mov_gs58_reg(Buffer *b, int dst) {
    emit_byte(b, 0x65);                  /* %gs segment override */
    emit_rex_wrb(b, 1, dst, 0);          /* REX.W [REX.R if dst>=8] */
    emit_byte(b, 0x8B);                  /* MOV r64, r/m64 */
    emit_modrm(b, 0, dst & 7, 4);        /* mod=00 reg=dst rm=4 (SIB follows) */
    emit_byte(b, 0x25);                  /* SIB: scale=00 index=4 base=5 → [disp32] */
    emit_int32(b, 0x58);                 /* disp32 = 0x58 → %gs:0x58 */
}

/* Emit `mov dst, [rip+0]` (RIP-relative 32-bit load zero-extending into 64-bit reg)
 * and return the disp32 patch offset.  Used to load 32-bit _tls_index. */
static size_t emit_load_rip32(Buffer *b, int dst) {
    if (dst >= 8)
        emit_byte(b, 0x44);              /* REX.R for high reg (R8..R15) */
    emit_byte(b, 0x8B);                  /* MOV r32, r/m32 */
    emit_modrm(b, 0, dst & 7, 5);        /* mod=00 reg=dst rm=5 (RIP-relative) */
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Emit `addq dst, [rip+0]` (RIP-relative qword add) and return the disp32
 * patch offset.  Encoding: REX.W 03 /r with mod=00 rm=5 (RIP-relative).
 * Used for TLS Initial-Exec: add the TPOFF loaded from a GOT slot. */
static size_t emit_add_rip(Buffer *b, int dst) {
    emit_rex_wrb(b, 1, dst, 0 /* B unused — rm=5 is RIP */);
    emit_byte(b, 0x03);
    emit_modrm(b, 0, dst & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Patch a rel32 at `patch_off` to jump to `target_off`.  The rel32 is relative
 * to the byte after the 4-byte field (i.e. patch_off+4). */
static void patch_rel32(Buffer *b, size_t patch_off, size_t target_off) {
    int32_t rel = (int32_t)((int64_t)target_off - (int64_t)(patch_off + 4));
    memcpy(b->data + patch_off, &rel, 4);
}

/* test %r, %r  →  REX 85 [ModRM: reg=r, rm=r, mod=11] — sets ZF if r == 0 */
static void emit_test_rr(Buffer *b, int r) {
    int sfk = spill_fwd_begin_keep();
    emit_rex_wrb(b, 1, r, r);
    emit_byte(b, 0x85);
    emit_modrm(b, 3, r, r);
    spill_fwd_end_keep(sfk);
}

/* setcc %r (low 8 bits).  Encoded: 0F 9x [ModRM: mod=11, reg=0, rm=r].
 * Uses no REX-W (byte op); needs REX (no W) if r >= 4 to avoid AH/BH/CH/DH.
 * We emit REX (0x40) unconditionally for low-8 regs, and REX.B (0x41) for r8-r15. */
static void emit_setcc_r(Buffer *b, uint8_t cc_opcode, int r) {
    int sf = spill_fwd_begin_dst(r);
    /* Need REX to force sil/dil/bpl/spl for regs 4-7, and REX.B for r8-r15. */
    uint8_t rex = 0x40 | ((r & 8) >> 3);
    emit_byte(b, rex);
    emit_byte(b, 0x0F);
    emit_byte(b, cc_opcode);
    emit_modrm(b, 3, 0, r & 7);
    spill_fwd_end_dst(sf, r);
}

/* xor %r, %r  →  REX 31 [ModRM: reg=r, rm=r, mod=11] — zero r */
static void emit_xor_rr(Buffer *b, int r) {
    int sf = spill_fwd_begin_dst(r);
    emit_rex_wrb(b, 1, r, r);
    emit_byte(b, 0x31);
    emit_modrm(b, 3, r, r);
    spill_fwd_end_dst(sf, r);
}

/* xor %src_l, %dst_l — byte XOR.  REX forces sil/dil/bpl/spl for r4-r7. */
static void emit_xor8_rr(Buffer *b, int dst, int src) {
    int sf = spill_fwd_begin_dst(dst);
    uint8_t rex = 0x40 | ((src & 8) ? 4 : 0) | ((dst & 8) ? 1 : 0);
    emit_byte(b, rex);
    emit_byte(b, 0x30); /* xor r/m8, r8 */
    emit_modrm(b, 3, src & 7, dst & 7);
    spill_fwd_end_dst(sf, dst);
}

/* ---- SSE scalar emitters ---------------------------------------- */
/* XMM register ids are 0-15 (native ModRM codes, REX.B/R extended for   */
/* xmm8-xmm15).  These mirror the GP emitters but use the F2/F3 0F      */
/* opcode space.                                                         */

/* movaps xmm_dst, xmm_src  →  0F 28 /r.  Copies all 128 bits so a
 * 16-byte vector in one XMM survives a reg-reg move. */
static void emit_sse_mov_rr(Buffer *b, int dst, int src) {
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x28);
    emit_modrm(b, 3, dst & 7, src & 7);
}

/* VEX prefix for the 0F map, W=0, no extra vvvv operand.
 * L=1 → 256-bit (YMM), L=0 → 128-bit.  R from `xmm`, B from `base`. */
static void emit_vex_0f(Buffer *b, int xmm, int base, int L) {
    int R = (xmm >> 3) & 1;
    int B = (base >> 3) & 1;
    int vvvv = 0xF;
    int pp = 0;
    if (!B) {
        emit_byte(b, 0xC5);
        emit_byte(b, (uint8_t)((R ? 0 : 0x80) | (vvvv << 3) | ((L ? 1 : 0) << 2) | pp));
    } else {
        emit_byte(b, 0xC4);
        emit_byte(b, (uint8_t)(((R ? 0 : 1) << 7) | (1 << 6) | ((B ? 0 : 1) << 5) | 1));
        emit_byte(b, (uint8_t)((vvvv << 3) | ((L ? 1 : 0) << 2) | pp));
    }
}

static void emit_vmovups_mem(Buffer *b, int xmm, int base, int off, int is_store) {
    emit_vex_0f(b, xmm, base, 1);
    emit_byte(b, is_store ? 0x11 : 0x10);
    emit_modrm_disp(b, xmm, base, off);
}

static void emit_vmovups_via_ptr(Buffer *b, int xmm, int ptr, int is_store) {
    emit_vex_0f(b, xmm, ptr, 1);
    emit_byte(b, is_store ? 0x11 : 0x10);
    emit_modrm_indirect(b, xmm, ptr);
}

/* EVEX prefix for the 0F map, W=0, no extra vvvv operand.
 * LLL=2 → 512-bit (ZMM).  Always pair with disp32 addressing so we do
 * not depend on EVEX compressed disp8*N. */
static void emit_evex_0f(Buffer *b, int xmm, int base, int LLL) {
    int R = (xmm >> 3) & 1;
    int B = (base >> 3) & 1;
    /* P0 is R̅ X̅ B̅ R̅′ 00 mm (mm=01 → 0F).  R′=0 for xmm0–15 so R̅′=1.
     * Putting R in B̅ / B in R̅′ encoded zmm8+ and [r8+] as the low regs. */
    uint8_t p0 = (uint8_t)(((R ? 0 : 1) << 7) | (1u << 6)
                           | ((B ? 0 : 1) << 5) | (1u << 4) | 0x01);
    uint8_t p1 = (uint8_t)((0xF << 3) | (1 << 2));
    uint8_t p2 = (uint8_t)(((LLL & 3) << 5) | (1 << 3));
    emit_byte(b, 0x62);
    emit_byte(b, p0);
    emit_byte(b, p1);
    emit_byte(b, p2);
}

static void emit_evex_modrm_disp32(Buffer *b, int reg_field, int base, int off) {
    int rm = base & 7;
    if (rm == 4) {
        emit_modrm(b, 2, reg_field & 7, 4);
        emit_byte(b, 0x24);
    } else {
        emit_modrm(b, 2, reg_field & 7, rm);
    }
    emit_int32(b, off);
}

static void emit_evex_vmovups_mem(Buffer *b, int xmm, int base, int off, int is_store) {
    emit_evex_0f(b, xmm, base, 2);
    emit_byte(b, is_store ? 0x11 : 0x10);
    emit_evex_modrm_disp32(b, xmm, base, off);
}

static void emit_evex_vmovups_via_ptr(Buffer *b, int xmm, int ptr, int is_store) {
    emit_evex_0f(b, xmm, ptr, 2);
    emit_byte(b, is_store ? 0x11 : 0x10);
    emit_evex_modrm_disp32(b, xmm, ptr, 0);
}

static void emit_evex_vmovaps_rr(Buffer *b, int dst, int src) {
    emit_evex_0f(b, dst, src, 2);
    emit_byte(b, 0x28);
    emit_modrm(b, 3, dst & 7, src & 7);
}

static void emit_vmovaps_rr(Buffer *b, int dst, int src) {
    emit_vex_0f(b, dst, src, 1);
    emit_byte(b, 0x28);
    emit_modrm(b, 3, dst & 7, src & 7);
}

/* movups xmm_dst, [rbp/rsp+off] */
static void emit_sse_load_spill(Buffer *b, int dst, int off) {
    int base = REG_RBP;
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_disp(b, dst, base, off);
}

/* movups [rbp/rsp+off], xmm_src */
static void emit_sse_store_spill(Buffer *b, int src, int off) {
    int base = REG_RBP;
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, src, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_disp(b, src, base, off);
}

/* SSE scalar arithmetic: add/sub/mul/div.
 *   op: 0x58=add 0x5C=sub 0x59=mul 0x5E=div
 * is_float (width 4) → single-precision (F3 prefix: addss etc.);
 * else double-precision (F2 prefix: addsd etc.).
 * Encoded <prefix> 0F <op> [ModRM: reg=dst, rm=src, mod=11]. */
static void emit_sse_arith(Buffer *b, int op, int dst, int src, int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, op);
    emit_modrm(b, 3, dst & 7, src & 7);
}

/* addsd/subsd/mulsd/divsd xmm, off(%rbp) — gcc -O0 memory operand form. */
static void emit_sse_arith_disp(Buffer *b, int op, int dst, int base, int off,
                                int is_float) {
    frame_base_off(&base, &off);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, op);
    emit_modrm_disp(b, dst, base, off);
}

static void emit_modrm_sib_disp(Buffer *b, int reg_field, int base, int index,
                                int scale2, int disp);

static void emit_sse_arith_sib(Buffer *b, int op, int dst, int base, int idx,
                               int scale2, int disp, int is_float) {
    frame_base_off(&base, &disp);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_if(b, 0, dst, idx, base);
    emit_byte(b, 0x0F);
    emit_byte(b, op);
    emit_modrm_sib_disp(b, dst, base, idx, scale2, disp);
}

static void emit_sse_arith_via_ptr(Buffer *b, int op, int dst, int ptr,
                                   int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, dst, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, op);
    emit_modrm_indirect(b, dst, ptr);
}

/* add/sub/and/or/xor symb(,%idx,scale), %dst — R_X86_64_32S patch at disp. */
static size_t emit_arith_rm_abs32(Buffer *b, uint8_t op, int dst,
                                  int index, int scale2, int width) {
    int op_w = alu_w64(width);
    uint8_t rm_op = (uint8_t)(op + 2);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, op_w, dst, 0, index);
        emit_byte(b, rm_op);
        emit_modrm(b, 2, dst & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, op_w, dst, idx, 0);
        emit_byte(b, rm_op);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* addsd/subsd/mulsd/divsd symb(,%idx,scale), %xmm — R_X86_64_32S patch. */
static size_t emit_sse_arith_abs32(Buffer *b, int op, int dst,
                                   int index, int scale2, int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, 0, dst, 0, index);
        emit_byte(b, 0x0F);
        emit_byte(b, op);
        emit_modrm(b, 2, dst & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, 0, dst, idx, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, op);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Ordered comparison of two SSE scalars.  is_float → ucomiss (0F 2E /r);
 * else ucomisd (66 0F 2E /r).  Sets ZF/CF/PF. */
static void emit_sse_ucomi(Buffer *b, int a, int b_xmm, int is_float) {
    if (!is_float) emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, a, b_xmm);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x2E);
    emit_modrm(b, 3, a & 7, b_xmm & 7);
}

/* cvtsi2ss/sd xmm, r/m64  →  (F3 or F2) REX.W 0F 2A /r. */
static void emit_sse_cvtsi2s(Buffer *b, int xmm, int gp, int is_64, int is_dst_float) {
    emit_byte(b, is_dst_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, is_64 ? 1 : 0, xmm, gp);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x2A);
    emit_modrm(b, 3, xmm & 7, gp & 7);
}

/* cvttsd2si r/m64, xmm  →  F2 REX.W 0F 2C /r.  Converts a double to a
 * signed GP integer, TRUNCATING toward zero (C semantics).  Note: the
 * non-truncating variant cvtsd2si honors the MXCSR rounding mode and would
 * round 3.5 to 4; cvtt* always truncates regardless. */
static void emit_sse_cvtsd2si(Buffer *b, int gp, int xmm, int is_64) {
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, is_64 ? 1 : 0, gp, xmm);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x2C);
    emit_modrm(b, 3, gp & 7, xmm & 7);
}

/* cvttss2si r/m64, xmm  →  F3 REX.W 0F 2C /r.  Converts a float to a
 * signed GP integer, TRUNCATING toward zero (C semantics).  Note: the
 * non-truncating variant cvtss2si honors the MXCSR rounding mode and would
 * round 3.5 to 4; cvtt* always truncates regardless. */
static void emit_sse_cvtss2si(Buffer *b, int gp, int xmm, int is_64) {
    emit_byte(b, 0xF3);
    emit_rex_wrb(b, is_64 ? 1 : 0, gp, xmm);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x2C);
    emit_modrm(b, 3, gp & 7, xmm & 7);
}

/* cvtss2sd xmm_dst, xmm_src  →  F3 0F 5A /r.  Widens a float (low 32 bits)
 * to a double in the low 64 bits. */
static void emit_sse_cvtss2sd(Buffer *b, int dst, int src) {
    emit_byte(b, 0xF3);
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x5A);
    emit_modrm(b, 3, dst & 7, src & 7);
}

/* cvtsd2ss xmm_dst, xmm_src  →  F2 0F 5A /r.  Narrows a double to a float
 * in the low 32 bits. */
static void emit_sse_cvtsd2ss(Buffer *b, int dst, int src) {
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x5A);
    emit_modrm(b, 3, dst & 7, src & 7);
}

/* movq xmm_dst, gp_src  →  66 REX.W 0F 6E /r.  Loads 64 bits from a GP
 * register into the low 64 bits of an XMM register (used to materialize
 * float/double constants: movabs rax, bits; movq xmm, rax). */
static void emit_movq_xmm_gp(Buffer *b, int xmm, int gp) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 1, xmm, gp);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x6E);
    emit_modrm(b, 3, xmm & 7, gp & 7);
}

/* movd/movq the other way: GP gets the low 4 or 8 bytes of an XMM. */
static void emit_movd_xmm_gp(Buffer *b, int xmm, int gp) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, xmm, gp);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x6E);
    emit_modrm(b, 3, xmm & 7, gp & 7);
}

static void emit_movd_gp_xmm(Buffer *b, int gp, int xmm) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, xmm, gp);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x7E);
    emit_modrm(b, 3, xmm & 7, gp & 7);
}

static void emit_movq_gp_xmm(Buffer *b, int gp, int xmm) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 1, xmm, gp);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x7E);
    emit_modrm(b, 3, xmm & 7, gp & 7);
}

/* mov %reg, [rsp+off]  →  REX.W 89 [mod reg rm=4 SIB=0x24] disp.  off must be
 * non-negative (the save area sits at/below rsp). */
static void emit_store_rsp_off(Buffer *b, int reg, int off) {
    emit_rex_wrb(b, 1, reg, REG_RSP);
    emit_byte(b, 0x89);
    if (off >= 0 && off <= 127) {
        emit_modrm(b, 1, reg, 4);
        emit_byte(b, 0x24);  /* SIB: base=rsp, index=none */
        emit_byte(b, (uint8_t)off);
    } else {
        emit_modrm(b, 2, reg, 4);
        emit_byte(b, 0x24);
        emit_int32(b, off);
    }
}

/* movsd [rsp], xmm_src  →  F2 0F 11 [mod=00 reg=src rm=4 SIB=0x24].  Used in
 * the prologue push-then-pop dance to push an XMM arg onto the stack. */
static void emit_sse_store_rsp(Buffer *b, int src) {
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, 0, src, REG_RSP);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm(b, 0, src & 7, 4);
    emit_byte(b, 0x24);  /* SIB: base=rsp, index=none */
}

/* movups [rsp], xmm_src  →  0F 11 [mod=00 reg=src rm=4 SIB=0x24].  16-byte
 * SSE+SSEUP vector push; unaligned so the dance need not 16-align rsp. */
static void emit_movups_store_rsp(Buffer *b, int src) {
    emit_rex_wrb(b, 0, src, REG_RSP);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm(b, 0, src & 7, 4);
    emit_byte(b, 0x24);
}

/* movaps xmm_dst, [rsp+off]  →  0F 29 [mod dst rm=4 SIB=0x24] disp.  Saves an
 * FP arg register into the variadic save area (16-byte aligned slots). */
static void emit_sse_store_rsp_off(Buffer *b, int dst, int off) {
    emit_rex_wrb(b, 0, dst, REG_RSP);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x29);
    if (off >= 0 && off <= 127) {
        emit_modrm(b, 1, dst, 4);
        emit_byte(b, 0x24);
        emit_byte(b, (uint8_t)off);
    } else {
        emit_modrm(b, 2, dst, 4);
        emit_byte(b, 0x24);
        emit_int32(b, off);
    }
}

/* movsd xmm_dst, [base+off] (load)  →  F2 0F 10 [mod dst rm=base] disp.
 * Generic: base is any register (encoding handles [rsp]-style SIB as needed). */
static void emit_sse_load_base_off(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    if (off >= -128 && off <= 127) {
        if (base == REG_RSP) {
            emit_modrm(b, 1, dst, 4);
            emit_byte(b, 0x24);
            emit_byte(b, (uint8_t)(off & 0xFF));
        } else {
            emit_modrm(b, 1, dst, base);
            emit_byte(b, (uint8_t)(off & 0xFF));
        }
    } else {
        if (base == REG_RSP) {
            emit_modrm(b, 2, dst, 4);
            emit_byte(b, 0x24);
        } else {
            emit_modrm(b, 2, dst, base);
        }
        emit_int32(b, off);
    }
}

/* movsd xmm_dst, [rsp]  →  F2 0F 10 [mod=00 reg=dst rm=4 SIB=0x24].  Pops an
 * XMM arg off the stack in the prologue dance. */
static void emit_sse_load_rsp(Buffer *b, int dst) {
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, 0, dst, REG_RSP);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm(b, 0, dst & 7, 4);
    emit_byte(b, 0x24);  /* SIB: base=rsp, index=none */
}

/* movups xmm_dst, [rsp]  →  0F 10 [mod=00 reg=dst rm=4 SIB=0x24]. */
static void emit_movups_load_rsp(Buffer *b, int dst) {
    emit_rex_wrb(b, 0, dst, REG_RSP);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm(b, 0, dst & 7, 4);
    emit_byte(b, 0x24);
}

/* jmp rel32  →  E9 rel32.  Returns offset of the rel32 field for patching. */
static size_t emit_jmp_rel32(Buffer *b) {
    emit_byte(b, 0xE9);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Jcc rel32  →  0F 8x rel32.  Returns offset of the rel32 field for patching. */
static size_t emit_jcc_rel32(Buffer *b, uint8_t cc_opcode) {
    emit_byte(b, 0x0F);
    emit_byte(b, cc_opcode);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Backward short jumps when the target is already placed (gcc -O0).
 * cc_opcode is the near form (0x80|cc).  Returns 1 if a short insn was emitted. */
static int emit_jmp_short_to(Buffer *b, size_t target) {
    size_t after = b->len + 2;
    int64_t rel = (int64_t)target - (int64_t)after;
    if (rel < -128 || rel > 127) return 0;
    emit_byte(b, 0xEB);
    emit_byte(b, (uint8_t)rel);
    return 1;
}

static int emit_jcc_short_to(Buffer *b, uint8_t cc_opcode, size_t target) {
    size_t after = b->len + 2;
    int64_t rel = (int64_t)target - (int64_t)after;
    if (rel < -128 || rel > 127) return 0;
    emit_byte(b, (uint8_t)(0x70 | (cc_opcode & 0x0F)));
    emit_byte(b, (uint8_t)rel);
    return 1;
}

/* omit-fp: rsp-relative frame via frame_base_off. */
static int curr_omit_fp = 0;
static int curr_prologue_stack = 0;
static int curr_rsp_delta = 0;

/* push %r  →  50+r  (with REX.B for r8-r15) */
static void emit_push_r(Buffer *b, int r) {
    if (r >= 8) emit_byte(b, 0x41);  /* REX.B */
    emit_byte(b, (uint8_t)(0x50 | (r & 7)));
    curr_rsp_delta += 8;
}

/* pop %r  →  58+r  (with REX.B for r8-r15) */
static void emit_pop_r(Buffer *b, int r) {
    int sf = spill_fwd_begin_dst(r);
    if (r >= 8) emit_byte(b, 0x41);
    emit_byte(b, (uint8_t)(0x58 | (r & 7)));
    spill_fwd_end_dst(sf, r);
    curr_rsp_delta -= 8;
}

/* sub $imm, %rsp — used for alignment padding.  imm8 form matches gcc. */
static void emit_sub_rsp_imm32(Buffer *b, int32_t imm) {
    if (imm == 0) return;
    curr_rsp_delta += imm;
    emit_rex_w(b);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_byte(b, 0xEC);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_byte(b, 0xEC);
        emit_int32(b, imm);
    }
}

/* add $imm, %rsp */
static void emit_add_rsp_imm32(Buffer *b, int32_t imm) {
    if (imm == 0) return;
    curr_rsp_delta -= imm;
    emit_rex_w(b);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_byte(b, 0xC4);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_byte(b, 0xC4);
        emit_int32(b, imm);
    }
}

/* Push/pop an XMM/YMM arg in the SysV dance.  32-byte vectors use
 * vmovups ymm and a 32-byte slot; 16-byte use movups; scalars stay 8-byte. */
static void emit_xmm_push(Buffer *b, int xmm, int nbytes) {
    int n = nbytes >= 64 ? 64 : nbytes >= 32 ? 32 : nbytes >= 16 ? 16 : 8;
    emit_sub_rsp_imm32(b, n);
    if (n >= 64) emit_evex_vmovups_mem(b, xmm, REG_RSP, 0, 1);
    else if (n >= 32) emit_vmovups_mem(b, xmm, REG_RSP, 0, 1);
    else if (n >= 16) emit_movups_store_rsp(b, xmm);
    else emit_sse_store_rsp(b, xmm);
}
static void emit_xmm_pop(Buffer *b, int xmm, int nbytes) {
    int n = nbytes >= 64 ? 64 : nbytes >= 32 ? 32 : nbytes >= 16 ? 16 : 8;
    if (n >= 64) emit_evex_vmovups_mem(b, xmm, REG_RSP, 0, 0);
    else if (n >= 32) emit_vmovups_mem(b, xmm, REG_RSP, 0, 0);
    else if (n >= 16) emit_movups_load_rsp(b, xmm);
    else emit_sse_load_rsp(b, xmm);
    emit_add_rsp_imm32(b, n);
}

/* call rel32  →  E8 rel32.  Returns offset of the rel32 field for patching. */
static size_t emit_call_rel32(Buffer *b) {
    spill_fwd_hold = 0;
    spill_fwd_n = 0;
    emit_byte(b, 0xE8);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* call *%reg  →  FF /2 [ModRM: mod=11, reg=2, rm=reg].  Indirect call through
 * a register holding a function pointer.  REX.B (0x41) for reg >= 8. */
static void emit_indirect_call(Buffer *b, int reg) {
    spill_fwd_hold = 0;
    spill_fwd_n = 0;
    if (reg >= 8) emit_byte(b, 0x41);  /* REX.B */
    emit_byte(b, 0xFF);
    emit_modrm(b, 3, 2, reg & 7);
}

/* PLT emission (emit_plt0 / emit_plt_entry) has been moved to the linker
 * (src/link.c): the PLT must be built after all modules are merged, since its
 * final code-buffer offset depends on the total merged .text length.  codegen
 * now records cross-module references as relocations instead. */

/* ================================================================== */
/* x87 FPU emission — long double (80-bit extended, width 16)          */
/*                                                                      */
/* Long doubles never occupy XMM registers.  Each SSA ld value has a
 * 16-byte home (ld_off[v]) and may also live in the x87 register stack.
 * Codegen tracks a multi-depth stack (up to 8) of SSA ids so loop-carried
 * values and hot constants can stay in st(i) across a backedge — matching
 * gcc's fxch-based shape.  Homes are synced before edges that leave the
 * residency region; exit paths discard the register stack with fstp.     */
/*                                                                      */
/* x87 memory operands use the `/r` encoding: opcode DB (low) with the
 * reg field of ModRM selecting the operation (0=fild, 1=fisttp, 5=fldt,
 * 7=fstpt).  To keep ModRM simple we materialize each slot's address
 * into a GP scratch register first, then encode mod=00 rm=scratch.      */
/* ================================================================== */

#define X87_MAX_DEPTH 8

typedef struct {
    int v[X87_MAX_DEPTH]; /* v[0] = st(0) top; v[depth-1] = deepest */
    int depth;
} X87State;

typedef struct {
    size_t patch_at;
    size_t after;
    int target_lab;
    X87State st;
} X87FlushStub;

/* fldt m80real  →  DB /5 [mod=00 reg=5 rm=scratch].  Load 10-byte
 * extended from [scratch] into st0 (pushes the x87 stack).  `scratch` must
 * not be RSP/RBP (their mod=00 encodings are special).  RCX is used. */
static void emit_x87_fldtRCX(Buffer *b) {
    emit_byte(b, 0xDB);
    emit_modrm(b, 0, 5, REG_RCX & 7);
}

/* fstpt m80real  →  DB /7 [mod=00 reg=7 rm=scratch].  Store st0 to
 * [scratch] and pop the x87 stack. */
static void emit_x87_fstptRCX(Buffer *b) {
    emit_byte(b, 0xDB);
    emit_modrm(b, 0, 7, REG_RCX & 7);
}

/* faddp / fsubp / fmulp / fdivp  →  DE C1 / DE E1 / DE C9 / DE F9.
 * Binary x87 op: st1 = st1 op st0, pop st0.  Encoded with mod=11, rm=st0. */
static void emit_x87_arith_pop(Buffer *b, int op) {
    emit_byte(b, 0xDE);
    emit_byte(b, (uint8_t)op);
}

/* fadd/fmul/fsub/fdiv st0, st(i)  →  D8 C0+i / C8+i / E0+i / F0+i (no pop). */
static void emit_x87_arith_sti(Buffer *b, int op_base, int i) {
    emit_byte(b, 0xD8);
    emit_byte(b, (uint8_t)(op_base + (i & 7)));
}

/* faddp/fmulp/fsubp/fdivp st(i), st0  →  DE C0+i / C8+i / E0+i / F0+i. */
static void emit_x87_arith_pop_sti(Buffer *b, int op_base, int i) {
    emit_byte(b, 0xDE);
    emit_byte(b, (uint8_t)(op_base + (i & 7)));
}

/* fstpt [rsp]  →  DB /7 [mod=00 reg=7 rm=4 SIB=0x24].  Store st0 to a 16-byte
 * slot at [rsp] and pop.  Used to push long-double call args. */
static void emit_x87_fstpt_rsp(Buffer *b) {
    emit_byte(b, 0xDB);
    emit_modrm(b, 0, 7, 4); /* mod=00 rm=100 => SIB follows */
    emit_byte(b, 0x24);     /* SIB: base=rsp, index=none */
}

/* fcomip st0, st1  →  DF F1.  Compare st0 to st1, pop st0, set ZF/CF.
 * Used for long-double comparisons (IR_FCMP ld). */
static void emit_x87_fcomip(Buffer *b) {
    emit_byte(b, 0xDF);
    emit_byte(b, 0xF1);
}

/* fxch st(i) → D9 C8+i */
static void emit_x87_fxch(Buffer *b, int i) {
    emit_byte(b, 0xD9);
    emit_byte(b, (uint8_t)(0xC8 + (i & 7)));
}

/* fld st(i) → D9 C0+i (duplicate st(i) onto top) */
static void emit_x87_fld_sti(Buffer *b, int i) {
    emit_byte(b, 0xD9);
    emit_byte(b, (uint8_t)(0xC0 + (i & 7)));
}

/* fstp st(0) → DD D8 */
static void emit_x87_fstp_st0(Buffer *b) {
    emit_byte(b, 0xDD);
    emit_byte(b, 0xD8);
}

/* Forward declarations: these helpers live later in the file (with the other
 * SSE/GP emitters) but are referenced by the ld load/store wrappers below. */
static void emit_ld_addr(Buffer *b, int reg, int ld_off);
static void emit_store_base_off(Buffer *b, int base, int reg, int off);
static void emit_load_base_off(Buffer *b, int dst, int base, int off);
static void emit_x87_fldt_disp(Buffer *b, int base, int off);
static void emit_x87_fstpt_disp(Buffer *b, int base, int off);
static int value_is_ld(const IRFunction *fn, int v);
static int value_is_float_class(const IRFunction *fn, int v);

/* fldt m80 from [rip+disp].  Prefer over lea+fldtRCX so constants match
 * gcc -O0's fldt .LC(%rip).  Slot loads use emit_x87_fldt_disp. */
static size_t emit_x87_fldt_rip(Buffer *b) {
    emit_byte(b, 0xDB);
    emit_modrm(b, 0, 5, 5); /* mod=00 rm=5 → rip+disp32 */
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* True when SSA value `v` is an IR_CONST long double (rodata symbol). */
static int ld_is_const(const IRFunction *fn, const int *ssa_def, int v) {
    if (v < 0 || v >= fn->next_value_id || !ssa_def || ssa_def[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[ssa_def[v]];
    return d->op == IR_CONST && d->call_name != NULL;
}

static const char *ld_const_name(const IRFunction *fn, const int *ssa_def, int v) {
    return fn->insts.data[ssa_def[v]].call_name;
}

/* Check if a rodata 80-bit long double constant is +0.0L, +1.0L, or an exact
 * IEEE-754 binary32 normal value (avoids slow microcoded fldt on x86-64). */
static int ld_const_as_f32(EmitModule *out, const char *name,
                           uint32_t *f32_out, int *special_out) {
    if (!out || !name) return 0;
    int gsym = emit_module_find_symbol(out, name);
    if (gsym < 0 || out->syms[gsym].shndx != SECT_RODATA) return 0;
    uint64_t off = out->syms[gsym].value;
    if (off + 10 > out->rodata.len) return 0;
    uint64_t mant = 0;
    uint16_t sexp = 0;
    memcpy(&mant, out->rodata.data + off, 8);
    memcpy(&sexp, out->rodata.data + off + 8, 2);
    if (mant == 0 && sexp == 0) {
        *special_out = 1; /* +0.0L -> fldz */
        *f32_out = 0;
        return 1;
    }
    if (mant == 0x8000000000000000ULL && sexp == 0x3FFF) {
        *special_out = 2; /* +1.0L -> fld1 */
        *f32_out = 0x3F800000u;
        return 1;
    }
    if ((mant & 0x8000000000000000ULL) != 0
        && (mant & 0x000000FFFFFFFFFFULL) == 0) {
        int exp = (int)(sexp & 0x7FFF) - 16383;
        int sign = (sexp >> 15) & 1;
        if (exp >= -126 && exp <= 127) {
            *f32_out = ((uint32_t)sign << 31)
                     | ((uint32_t)(exp + 127) << 23)
                     | (uint32_t)((mant >> 40) & 0x7FFFFFu);
            *special_out = 0;
            return 1;
        }
    }
    return 0;
}

static int emit_rodata_f32_sym(EmitModule *out, uint32_t bits) {
    char sname[32];
    snprintf(sname, sizeof(sname), "__ld_f32_%08x", bits);
    int gsym = emit_module_find_symbol(out, sname);
    if (gsym >= 0) return gsym;
    while (out->rodata.len % 4) {
        char z = 0;
        buffer_append(&out->rodata, &z, 1);
    }
    size_t off = out->rodata.len;
    buffer_append(&out->rodata, (const char *)&bits, 4);
    if (out->rodata_align < 4) out->rodata_align = 4;
    return emit_module_add_symbol(out, sname, 0 /* STB_LOCAL */, 1, SECT_RODATA, off, 4);
}

/* fldt (or fast fldz/fld1/flds) from a rodata long-double constant. */
static int emit_ld_fldt_const(Buffer *b, EmitModule *out, const char *name) {
    if (!name) return 0;
    uint32_t f32 = 0;
    int special = 0;
    if (ld_const_as_f32(out, name, &f32, &special)) {
        if (special == 1) {
            emit_byte(b, 0xD9); emit_byte(b, 0xEE); /* fldz */
            return 1;
        }
        if (special == 2) {
            emit_byte(b, 0xD9); emit_byte(b, 0xE8); /* fld1 */
            return 1;
        }
        int fsym = emit_rodata_f32_sym(out, f32);
        emit_byte(b, 0xD9);
        emit_modrm(b, 0, 0, 5); /* flds [rip+disp32] */
        size_t patch = b->len;
        emit_int32(b, 0);
        emit_module_add_reloc(out, patch, R_X86_64_PC32, fsym, -4);
        return 1;
    }
    size_t patch = emit_x87_fldt_rip(b);
    int gsym = emit_module_find_symbol(out, name);
    if (gsym < 0) gsym = emit_module_add_undefined(out, name);
    emit_module_add_reloc(out, patch, R_X86_64_PC32, gsym, -4);
    return 1;
}

/* Materialize long-double value `v` into st0 from its frame slot. */
static void emit_ld_load(Buffer *b, int v, const int *ld_off) {
    emit_x87_fldt_disp(b, REG_RBP, ld_off[v]);
}

/* Store st0 into long-double value `v`'s slot and pop. */
static void emit_ld_store(Buffer *b, int v, const int *ld_off) {
    emit_x87_fstpt_disp(b, REG_RBP, ld_off[v]);
}

/* Load ld operand `v` into st0: CONST → fldt .LC(%rip), else slot. */
static void emit_ld_load_op(Buffer *b, EmitModule *out, const IRFunction *fn,
                            const int *ssa_def, int v, const int *ld_off) {
    if (ld_is_const(fn, ssa_def, v))
        emit_ld_fldt_const(b, out, ld_const_name(fn, ssa_def, v));
    else
        emit_ld_load(b, v, ld_off);
}


/* ---- Multi-slot x87 register stack -------------------------------- */

static void x87_clear(X87State *st) {
    st->depth = 0;
    for (int i = 0; i < X87_MAX_DEPTH; i++) st->v[i] = -1;
}

static int x87_find(const X87State *st, int val) {
    if (val < 0) return -1;
    for (int i = 0; i < st->depth; i++)
        if (st->v[i] == val) return i;
    return -1;
}

static void x87_fxch_state(Buffer *b, X87State *st, int i) {
    if (i <= 0 || i >= st->depth) return;
    emit_x87_fxch(b, i);
    int t = st->v[0];
    st->v[0] = st->v[i];
    st->v[i] = t;
}

/* Pop st0: store non-const to home (or discard const). */
static void x87_pop(Buffer *b, X87State *st, const int *ld_off,
                    const IRFunction *fn, const int *ssa_def) {
    if (st->depth <= 0) return;
    int top = st->v[0];
    if (top >= 0 && ld_is_const(fn, ssa_def, top))
        emit_x87_fstp_st0(b);
    else if (top >= 0 && ld_off && ld_off[top] != 0)
        emit_x87_fstpt_disp(b, REG_RBP, ld_off[top]);
    else if (top >= 0)
        emit_x87_fstp_st0(b);
    else
        emit_x87_fstp_st0(b);
    for (int i = 0; i < st->depth - 1; i++) st->v[i] = st->v[i + 1];
    st->depth--;
    st->v[st->depth] = -1;
}

static void x87_flush_all(Buffer *b, X87State *st, const int *ld_off,
                          const IRFunction *fn, const int *ssa_def) {
    while (st->depth > 0)
        x87_pop(b, st, ld_off, fn, ssa_def);
}

/* Record that an fld/fild/const just pushed `val` as the new st0. */
static void x87_note_push(X87State *st, int val) {
    if (st->depth >= X87_MAX_DEPTH) {
        /* Should have flushed before overflowing; drop deepest tracking. */
        st->depth = X87_MAX_DEPTH - 1;
    }
    for (int i = st->depth; i > 0; i--) st->v[i] = st->v[i - 1];
    st->v[0] = val;
    st->depth++;
}


/* st0 was popped by an instruction (faddp / fisttp / fstpt). */
static void x87_note_pop(X87State *st) {
    if (st->depth <= 0) return;
    for (int i = 0; i < st->depth - 1; i++) st->v[i] = st->v[i + 1];
    st->depth--;
    st->v[st->depth] = -1;
}





static void x87_rename(X87State *st, int from, int to) {
    if (from < 0 || to < 0) return;
    for (int i = 0; i < st->depth; i++)
        if (st->v[i] == from) st->v[i] = to;
}

/* True when inst references SSA value v as an operand. */
static int x87_inst_uses_v(const IRInst *n, int v) {
    if (n->a == v || n->b == v) return 1;
    if (n->op == IR_CALL && n->call_args) {
        for (int i = 0; i < n->call_nargs; i++)
            if (n->call_args[i] == v) return 1;
        if (n->call_callee == v) return 1;
    }
    return 0;
}

static int x87_is_barrier(const IRInst *n) {
    switch (n->op) {
    case IR_LABEL: case IR_BR: case IR_CBR: case IR_CALL:
    case IR_RETURN: case IR_JMP_PTR: case IR_BR_TABLE:
        return 1;
    default:
        return 0;
    }
}

/* Sole use of `dst` is an ld consumer we can feed from st0 (possibly after
 * intervening GP ops / other ld defs that push on top). */
static int x87_is_st0_consumer(const IRInst *n, int dst) {
    switch (n->op) {
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
    case IR_FCMP:
        return n->a == dst || n->b == dst;
    case IR_STORE_PTR: case IR_STORE:
        return n->b == dst;
    case IR_COPY: case IR_LOAD:
        return n->a == dst;
    case IR_FPTOSI: case IR_RETURN:
        return n->a == dst;
    default:
        return 0;
    }
}

/* Compat: flush entire stack (old st0/st1 API). */
static void x87_flush_stack(Buffer *b, X87State *st, const int *ld_off,
                            const IRFunction *fn, const int *ssa_def) {
    x87_flush_all(b, st, ld_off, fn, ssa_def);
}

/* True when a later instruction in this block consumes `dst` from st0.
 * Intervening GP arithmetic is fine (x87 is independent of the integer unit). */
static int x87_later_consumer(const IRFunction *fn, const char *skip_body,
                              const char *fused_skip, size_t j, int dst) {
    if (dst < 0 || dst >= fn->next_value_id) return 0;
    size_t k = j + 1;
    while (k < fn->insts.len) {
        const IRInst *sk = &fn->insts.data[k];
        if (sk->op == IR_DBG_VALUE) { k++; continue; }
        if (skip_body && skip_body[k]) { k++; continue; }
        if (fused_skip && fused_skip[k]) { k++; continue; }
        if (x87_is_barrier(sk)) return 0;
        if (x87_inst_uses_v(sk, dst))
            return x87_is_st0_consumer(sk, dst);
        k++;
    }
    return 0;
}


/* True if a later insn reloads `v` from ld_off (CALL args always fldt the
 * home; FCMP flushes then reloads; FPTOSI may reload after STORE pops). */
static int x87_later_home_uses(const IRFunction *fn, const char *skip_body,
                               const char *fused_skip, size_t j, int v) {
    if (v < 0 || !fn) return 0;
    size_t k = j + 1;
    while (k < fn->insts.len) {
        const IRInst *sk = &fn->insts.data[k];
        if (sk->op == IR_DBG_VALUE) { k++; continue; }
        if (skip_body && skip_body[k]) { k++; continue; }
        if (fused_skip && fused_skip[k]) { k++; continue; }
        if (sk->op == IR_FPTOSI && sk->a == v) return 1;
        if (sk->op == IR_FCMP && (sk->a == v || sk->b == v)) return 1;
        if (sk->op == IR_CALL && sk->call_args) {
            for (int i = 0; i < sk->call_nargs; i++)
                if (sk->call_args[i] == v) return 1;
        }
        /* STORE of a different slot still leaves this SSA live for later. */
        k++;
    }
    return 0;
}


/* Keep in st0 when the sole use is a later ld consumer in this BB,
 * OR when the next real use is an IR_COPY of dst (phi writeback) that we
 * can rename on the stack and carry across a backedge. */
static int x87_can_keep_st0(const IRFunction *fn, const char *skip_body,
                            const char *fused_skip, const int *raw_uses,
                            size_t j, int dst) {
    if (dst < 0) return 0;
    if (raw_uses && raw_uses[dst] == 1
        && x87_later_consumer(fn, skip_body, fused_skip, j, dst))
        return 1;
    /* Look for COPY dst' = dst before a BR/CBR — keep for residency. */
    size_t k = j + 1;
    while (k < fn->insts.len) {
        const IRInst *sk = &fn->insts.data[k];
        if (sk->op == IR_DBG_VALUE) { k++; continue; }
        if (skip_body && skip_body[k]) { k++; continue; }
        if (fused_skip && fused_skip[k]) { k++; continue; }
        if (sk->op == IR_COPY && sk->a == dst && value_is_ld(fn, sk->dst))
            return 1;
        if (x87_is_barrier(sk)) {
            /* BR/CBR: keep if this value is still on a live path into a COPY
             * in this block before the branch (already handled) or if uses
             * remain — prefer keep and let branch logic mirror homes. */
            return raw_uses && raw_uses[dst] >= 1;
        }
        if (x87_inst_uses_v(sk, dst))
            /* Multi-use values must hit a home: later FCMP flushes and
             * reloads, and in-place FMUL/FADD would clobber st0. */
            return raw_uses && raw_uses[dst] == 1
                && x87_is_st0_consumer(sk, dst);
        k++;
    }
    return 0;
}

/* If `v` is resident and still has other uses, write ld_off[v] without
 * changing the x87 stack.  Needed before an in-place op renames/clobbers
 * the slot (fmuls / fadd st(i)) while a later reload still needs the value. */
static void x87_mirror_if_multiuse(Buffer *b, X87State *st, const int *ld_off,
                                   const int *raw_uses, int v) {
    if (v < 0 || !raw_uses || raw_uses[v] <= 1) return;
    if (!ld_off || ld_off[v] == 0) return;
    int i = x87_find(st, v);
    if (i < 0) return;
    emit_x87_fld_sti(b, i);
    x87_note_push(st, v);
    emit_x87_fstpt_disp(b, REG_RBP, ld_off[v]);
    x87_note_pop(st);
}

/* Upcoming sole use of `dst` is commutative FADD/FMUL with `other` as the
 * other operand (so we can push dst on top of other already in st0). */
static int x87_push_on_other(const IRFunction *fn, const char *skip_body,
                             const char *fused_skip, const int *raw_uses,
                             size_t j, int dst, int other) {
    if (other < 0 || dst < 0) return 0;
    if (!raw_uses || raw_uses[dst] != 1) return 0;
    size_t k = j + 1;
    while (k < fn->insts.len) {
        const IRInst *sk = &fn->insts.data[k];
        if (sk->op == IR_DBG_VALUE) { k++; continue; }
        if (skip_body && skip_body[k]) { k++; continue; }
        if (fused_skip && fused_skip[k]) { k++; continue; }
        if (x87_is_barrier(sk)) return 0;
        if (x87_inst_uses_v(sk, dst)) {
            if ((sk->op == IR_FADD || sk->op == IR_FMUL)
                && ((sk->a == dst && sk->b == other)
                    || (sk->b == dst && sk->a == other)))
                return 1;
            return 0;
        }
        k++;
    }
    return 0;
}

/* lea %dst, [rsp]  →  REX 8D [ModRM: mod=00, rm=100 (SIB)] [SIB: base=rsp] */
static void emit_lea_rsp0(Buffer *b, int dst) {
    emit_rex_wrb(b, 1, dst, REG_RSP);
    emit_byte(b, 0x8D);
    emit_modrm(b, 0, dst & 7, 4);
    emit_byte(b, 0x24);
}

/* shr $imm8, %dst  →  REX C1 /5 ib */
static void emit_shr_imm8(Buffer *b, int dst, uint8_t imm) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, 0, dst);
    emit_byte(b, 0xC1);
    emit_modrm(b, 3, 5, dst);
    emit_byte(b, imm);
    spill_fwd_end_dst(sf, dst);
}

/* and $imm32, %dst  →  REX 81 /4 id */
static void emit_and_imm32(Buffer *b, int dst, int32_t imm) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, 0, dst);
    emit_byte(b, 0x81);
    emit_modrm(b, 3, 4, dst);
    emit_int32(b, imm);
    spill_fwd_end_dst(sf, dst);
}

/* Load the integer in GP register `src` into long-double value `dst`'s slot
 * via x87: stage src in the slot, fild it, fstpt the result back.
 * int→long-double (IR_SITOFP ld).  Clobbers RAX/RCX/RDX. */
/* Convert GP int in `src` to long double in st0, using dst's slot as scratch
 * for the fild memory operand.  Does NOT store the result; caller decides
 * whether to fstpt or keep st0.  Clobbers RDX when src is u64. */
static void emit_ld_from_gp_int_st0(Buffer *b, int src, int dst, const int *ld_off,
                                   int src_w, int src_u) {
    int off = ld_off[dst];
    if (src_w == 8 && src_u) {
        /* fild reads a signed integer, so a value above 2^63 would come out
         * negative.  Feed it as 2*(u>>1) + (u&1) instead: both halves fit in
         * 63 bits and the x87's 64-bit mantissa holds each exactly. */
        emit_mov_rr(b, REG_RDX, src);
        emit_shr_imm8(b, REG_RDX, 1);
        emit_store_base_off(b, REG_RBP, REG_RDX, off);
        emit_byte(b, 0xDF); emit_modrm_disp(b, 5, REG_RBP, off); /* fild qword */
        emit_byte(b, 0xD8); emit_byte(b, 0xC0);                   /* fadd st0,st0 */
        emit_mov_rr(b, REG_RDX, src);
        emit_and_imm32(b, REG_RDX, 1);
        emit_store_base_off(b, REG_RBP, REG_RDX, off);
        emit_byte(b, 0xDF); emit_modrm_disp(b, 5, REG_RBP, off); /* fild qword */
        emit_byte(b, 0xDE); emit_byte(b, 0xC1);                   /* faddp st1,st0 */
    } else if (src_w == 8 || src_u) {
        /* Signed 64-bit, or a narrower unsigned whose register is already
         * zero-extended: both are correct as a signed 64-bit fild. */
        emit_store_base_off(b, REG_RBP, src, off);
        emit_byte(b, 0xDF); emit_modrm_disp(b, 5, REG_RBP, off); /* fild qword */
    } else {
        /* 32-bit store matching 32-bit fildl to avoid store-forwarding stall. */
        emit_rex_if(b, 0, src, 0, REG_RBP);
        emit_byte(b, 0x89);
        emit_modrm_disp(b, src, REG_RBP, off);
        emit_byte(b, 0xDB); emit_modrm_disp(b, 0, REG_RBP, off); /* fild dword */
    }
}


/* SysV AMD64: first 6 integer args in rdi, rsi, rdx, rcx, r8, r9. */
static const int SYSV_ARG_REGS[6] = {
    REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9
};

/* Microsoft x64: 4 integer args in rcx, rdx, r8, r9. */
static const int WIN64_ARG_REGS[4] = {
    REG_RCX, REG_RDX, REG_R8, REG_R9
};

/* ================================================================== */
/* Stack-frame helpers                                                 */
/*                                                                      */
/* curr_cs_count is set once per function in codegen() to the number of */
/* callee-saved GP registers that are pushed in the prologue (0-3:      */
/* RBX, R12, R13).  Spill offsets must account for this save area       */
/* because it sits between rbp and the spill region:                    */
/*                                                                      */
/*   rbp     → saved rbp                                                */
/*   rbp-8   → saved RBX (if used)                                      */
/*   rbp-16  → saved R12 (if used)                                      */
/*   rbp-24  → saved R13 (if used)                                      */
/*   rbp-32  → spill slot 0 (prev was rbp-8 → BUG!)                     */
/*   ...                                                                 */
/* ================================================================== */

static int curr_cs_count = 0;
static const IRFunction *curr_fn = NULL;
static EmitModule *curr_out = NULL;
static int curr_xmm_spill = 16;

static int spill_offset(int slot) { return -8 * (slot + 1 + curr_cs_count); }

static int frame_addr_off(int rbp_off) {
    if (!curr_omit_fp) return rbp_off;
    int o = rbp_off + 8 * curr_cs_count + curr_prologue_stack + curr_rsp_delta;
    /* Conventional incoming offs are rbp+16+8*k (ret + saved rbp).
     * omit-fp does not push rbp, so fold that 8B out for ABI incomings. */
    if (rbp_off >= 16)
        o -= 8;
    return o;
}

static void frame_base_off(int *base, int *off) {
    if (curr_omit_fp && *base == REG_RBP) {
        *off = frame_addr_off(*off);
        *base = REG_RSP;
    }
}

/* Remap frame base for one-shot call sites that pass REG_RBP + rbp_off. */
static int frame_reg_for(int *off) {
    int base = REG_RBP;
    frame_base_off(&base, off);
    return base;
}

static void emit_store_spill(Buffer *b, int reg, int off) {
    int base = REG_RBP, aoff = off;
    frame_base_off(&base, &aoff);
    int sf = spill_fwd_begin_keep();
    emit_rex_wrb(b, 1, reg, base);
    emit_byte(b, 0x89);
    emit_modrm_disp(b, reg, base, aoff);
    spill_fwd_end_keep(sf);
    spill_fwd_note_store(reg, off);
}

static void emit_load_spill(Buffer *b, int reg, int off) {
    int src = spill_fwd_find(off);
    if (src >= 0) {
        if (reg != src) {
            emit_mov_rr(b, reg, src);
            /* Both src and reg hold the value; track reg so a later
             * ensure into the same temp is a no-op after a non-clobbering
             * lea (held below). */
            spill_fwd_note_store(reg, off);
        }
        return;
    }
    int base = REG_RBP, aoff = off;
    frame_base_off(&base, &aoff);
    int sf = spill_fwd_begin_dst(reg);
    emit_rex_wrb(b, 1, reg, base);
    emit_byte(b, 0x8B);
    emit_modrm_disp(b, reg, base, aoff);
    spill_fwd_end_dst(sf, reg);
    spill_fwd_note_store(reg, off);
}

static void emit_lea_rbp(Buffer *b, int dst, int off) {
    int base = REG_RBP;
    frame_base_off(&base, &off);
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, dst, base);
    emit_byte(b, 0x8D);
    emit_modrm_disp(b, dst, base, off);
    spill_fwd_end_dst(sf, dst);
}

/* lea dst, disp(base) — 32-bit/64-bit address math for x+imm when dst != base.
 * Handles R12 (rm=4 via SIB 0x24) and R13 (rm=5 via disp8/disp32); only
 * skips RSP/RBP. */
static int emit_lea_reg_disp(Buffer *b, int dst, int base, int32_t disp, int width) {
    if (base == REG_RSP || base == REG_RBP) return 0;
    int w64 = alu_w64(width);
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_if(b, w64, dst, 0, base);
    emit_byte(b, 0x8D);
    if ((base & 7) == 4) { /* r12: needs SIB byte 0x24 */
        if (disp == 0) {
            emit_modrm(b, 0, dst, 4);
            emit_byte(b, 0x24);
        } else if (disp >= -128 && disp <= 127) {
            emit_modrm(b, 1, dst, 4);
            emit_byte(b, 0x24);
            emit_byte(b, (uint8_t)(disp & 0xFF));
        } else {
            emit_modrm(b, 2, dst, 4);
            emit_byte(b, 0x24);
            emit_int32(b, disp);
        }
        spill_fwd_end_dst(sf, dst);
        return 1;
    }
    if (disp == 0 && (base & 7) != 5) {
        emit_modrm(b, 0, dst, base);
    } else if (disp >= -128 && disp <= 127) {
        emit_modrm(b, 1, dst, base);
        emit_byte(b, (uint8_t)(disp & 0xFF));
    } else {
        emit_modrm(b, 2, dst, base);
        emit_int32(b, disp);
    }
    spill_fwd_end_dst(sf, dst);
    return 1;
}

/* lea dst, (r1, r2, 1) — 3-operand register add when dst != r1 && dst != r2.
 * Width-4 matches 32-bit ADD: 0x67 so only the low halves participate
 * (same rationale as emit_lea_sib). */
static int emit_lea_reg_reg(Buffer *b, int dst, int r1, int r2, int width) {
    if (r1 == REG_RSP || r2 == REG_RSP) return 0;
    if ((r1 & 7) == 5 && (r2 & 7) != 5) { int t = r1; r1 = r2; r2 = t; }
    int w64 = alu_w64(width);
    int addr32 = (width == 4);
    int sf = spill_fwd_begin_dst(dst);
    if (addr32)
        emit_byte(b, 0x67);
    emit_rex_if(b, w64, dst, r2, r1);
    emit_byte(b, 0x8D);
    if ((r1 & 7) == 5) {
        emit_modrm(b, 1, dst, 4);
        emit_byte(b, (uint8_t)(((r2 & 7) << 3) | (r1 & 7)));
        emit_byte(b, 0);
    } else {
        emit_modrm(b, 0, dst, 4);
        emit_byte(b, (uint8_t)(((r2 & 7) << 3) | (r1 & 7)));
    }
    spill_fwd_end_dst(sf, dst);
    return 1;
}

/* lea dst, disp(base, index, 2^scale2).  Index must not be RSP.  dst may
 * alias base or index (x86 LEA reads both before the write).
 * base < 0 encodes the no-base form lea disp32(,%index,scale) used for
 * strength-reduced x4/x8 (gcc -O1 shl $2/$3 -> lea). */
static int emit_lea_sib(Buffer *b, int dst, int base, int index, int scale2,
                        int32_t disp, int width) {
    if (index == REG_RSP || scale2 < 0 || scale2 > 3) return 0;
    if (base >= 0 && base == REG_RSP) return 0; /* keep callers on the simple forms */
    /* Width-4 arithmetic lea must match 32-bit ADD: only the low 32 bits of
     * base/index participate.  A plain REX.W-cleared lea still forms the
     * address with the full 64-bit regs, so leftover high bits (e.g. after a
     * 64-bit reload of a 32-bit stack slot) corrupt the sum and break
     * self-host fixed-point (GOT displacements in link.o).  Use the 0x67
     * address-size override so the SIB sum is eax+ecx-style. */
    int w64 = alu_w64(width);
    int addr32 = (width == 4);
    int sf = spill_fwd_begin_dst(dst);
    if (addr32)
        emit_byte(b, 0x67);
    if (base < 0) {
        /* mod=00 rm=4 SIB.base=5 → [scaled index] + disp32, no base reg.
         * REX.B unused; REX.X comes from index (same as mul strength-reduce). */
        emit_rex_if(b, w64, dst, index, 0);
        emit_byte(b, 0x8D);
        emit_modrm(b, 0, dst, 4);
        emit_byte(b, (uint8_t)(((scale2 & 3) << 6) | ((index & 7) << 3) | 5));
        emit_int32(b, (int)disp);
        spill_fwd_end_dst(sf, dst);
        return 1;
    }
    emit_rex_if(b, w64, dst, index, base);
    emit_byte(b, 0x8D);
    emit_modrm_sib_disp(b, dst, base, index, scale2, (int)disp);
    spill_fwd_end_dst(sf, dst);
    return 1;
}


/* lea dst_reg, [rip + disp32]  →  REX.W 8D [ModRM: mod=00 reg=dst rm=5] disp32.
 * Returns the file offset of the rel32 slot (caller records for later patch). */
static size_t emit_lea_rip(Buffer *b, int dst) {
    int sf = spill_fwd_begin_dst(dst);
    emit_rex_wrb(b, 1, dst, 0 /* B doesn't matter — rm=5 encodes RIP */);
    emit_byte(b, 0x8D);
    emit_modrm(b, 0, dst & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    spill_fwd_end_dst(sf, dst);
    return patch;
}

/* Emit `mov dst, [rip+0]` (RIP-relative qword load) and return the disp32
 * patch offset.  Encoding: REX.W 8B /r with mod=00 rm=5 (RIP-relative);
 * the /r reg field is the destination.  Used to load the *address* of an
 * external global from the GOT (GOTPCREL-style). */
static size_t emit_load_rip(Buffer *b, int dst) {
    emit_rex_wrb(b, 1, dst, 0 /* B unused — rm=5 is RIP */);
    emit_byte(b, 0x8B);
    emit_modrm(b, 0, dst & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* movzx/movsx/mov dst, symb(%rip) — gcc -O0 style for TU-local globals. */
static size_t emit_load_rip_w(Buffer *b, int dst, int width, int is_unsigned) {
    if (width == 1) {
        emit_rex_wrb(b, 1, dst, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB6 : 0xBE);
    } else if (width == 2) {
        emit_rex_wrb(b, 1, dst, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB7 : 0xBF);
    } else if (width == 4) {
        emit_rex_if(b, 0, dst, 0, 0);
        emit_byte(b, 0x8B);
    } else {
        emit_rex_wrb(b, 1, dst, 0);
        emit_byte(b, 0x8B);
    }
    emit_modrm(b, 0, dst & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

static size_t emit_store_rip_w(Buffer *b, int src, int width) {
    if (width == 1) {
        uint8_t rex = 0x40 | ((src & 8) >> 1);
        emit_byte(b, rex);
        emit_byte(b, 0x88);
    } else if (width == 2) {
        emit_byte(b, 0x66);
        emit_rex_if(b, 0, src, 0, 0);
        emit_byte(b, 0x89);
    } else if (width == 4) {
        emit_rex_if(b, 0, src, 0, 0);
        emit_byte(b, 0x89);
    } else {
        emit_rex_wrb(b, 1, src, 0);
        emit_byte(b, 0x89);
    }
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Emit ModRM for `[reg]` addressing where `reg` is a full 4-bit register id
 * (0..15).  Handles the two x86 special cases:
 *   - rbp (reg&7 == 5): mod=00 rm=5 means [disp32], not [rbp]. Use mod=01 disp8=0.
 *   - rsp (reg&7 == 4): rm=4 means SIB follows.  Emit SIB=0x24 (base=rsp, no idx, no scale).
 */
static void emit_modrm_indirect(Buffer *b, int reg_field, int base) {
    int rm = base & 7;
    if (rm == 4) {
        emit_modrm(b, 0, reg_field & 7, 4);
        emit_byte(b, 0x24);  /* SIB: scale=0, index=none(4), base=rsp(4) */
    } else if (rm == 5) {
        emit_modrm(b, 1, reg_field & 7, 5);
        emit_byte(b, 0);
    } else {
        emit_modrm(b, 0, reg_field & 7, rm);
    }
}

/* SSE load/store via pointer: movsd/movss xmm, [ptr] and [ptr], xmm.
 * is_float (width 4) → single-precision (F3 prefix, 4 bytes);
 * else double-precision (F2 prefix, 8 bytes).  Used for float loads/stores
 * through a pointer (pinned float variables). */
static void emit_sse_load_via_ptr(Buffer *b, int dst, int ptr, int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, dst, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_indirect(b, dst, ptr);
}
static void emit_sse_store_via_ptr(Buffer *b, int ptr, int src, int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, src, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_indirect(b, src, ptr);
}

/* movups xmm, [ptr] / [ptr], xmm — 16-byte unaligned, no alignment #GP. */
static void emit_movups_load_via_ptr(Buffer *b, int dst, int ptr) {
    emit_rex_wrb(b, 0, dst, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_indirect(b, dst, ptr);
}
static void emit_movups_store_via_ptr(Buffer *b, int ptr, int src) {
    emit_rex_wrb(b, 0, src, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_indirect(b, src, ptr);
}

/* movq xmm, [ptr] (F3 0F 7E) — 8-byte vector lane. */
static void emit_movq_xmm_mem(Buffer *b, int dst, int ptr) {
    emit_byte(b, 0xF3);
    emit_rex_wrb(b, 0, dst, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x7E);
    emit_modrm_indirect(b, dst, ptr);
}
static void emit_movq_mem_xmm(Buffer *b, int ptr, int src) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, src, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xD6);
    emit_modrm_indirect(b, src, ptr);
}

/* movd xmm, [ptr] (66 0F 6E) — 4-byte vector lane. */
static void emit_movd_xmm_mem(Buffer *b, int dst, int ptr) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, dst, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x6E);
    emit_modrm_indirect(b, dst, ptr);
}
static void emit_movd_mem_xmm(Buffer *b, int ptr, int src) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, src, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x7E);
    emit_modrm_indirect(b, src, ptr);
}

static void emit_vec_load_xmm(Buffer *b, int xmm, int ptr, int vec_sz) {
    if (vec_sz >= 64) emit_evex_vmovups_via_ptr(b, xmm, ptr, 0);
    else if (vec_sz >= 32) emit_vmovups_via_ptr(b, xmm, ptr, 0);
    else if (vec_sz >= 16) emit_movups_load_via_ptr(b, xmm, ptr);
    else if (vec_sz >= 8) emit_movq_xmm_mem(b, xmm, ptr);
    else emit_movd_xmm_mem(b, xmm, ptr);
}
static void emit_vec_store_xmm(Buffer *b, int ptr, int xmm, int vec_sz) {
    if (vec_sz >= 64) emit_evex_vmovups_via_ptr(b, xmm, ptr, 1);
    else if (vec_sz >= 32) emit_vmovups_via_ptr(b, xmm, ptr, 1);
    else if (vec_sz >= 16) emit_movups_store_via_ptr(b, ptr, xmm);
    else if (vec_sz >= 8) emit_movq_mem_xmm(b, ptr, xmm);
    else emit_movd_mem_xmm(b, ptr, xmm);
}

static void emit_sse_int_rr(Buffer *b, int opcode, int dst, int src) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, (uint8_t)opcode);
    emit_modrm(b, 3, dst & 7, src & 7);
}

static void emit_sse_imm8_rr(Buffer *b, int opcode, int dst, int src,
                             uint8_t imm) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, dst, src);
    emit_byte(b, 0x0F);
    emit_byte(b, (uint8_t)opcode);
    emit_modrm(b, 3, dst & 7, src & 7);
    emit_byte(b, imm);
}

static void emit_sse_pshuflw0(Buffer *b, int xmm) {
    emit_byte(b, 0xF2);
    emit_rex_wrb(b, 0, xmm, xmm);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x70);
    emit_modrm(b, 3, xmm & 7, xmm & 7);
    emit_byte(b, 0x00);
}

static void emit_sse_pshufd0(Buffer *b, int xmm) {
    emit_sse_imm8_rr(b, 0x70, xmm, xmm, 0x00);
}

static void emit_sse_psrlw8(Buffer *b, int xmm) {
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, 2, xmm);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x71);
    emit_modrm(b, 3, 2, xmm & 7);
    emit_byte(b, 8);
}

/* mov [ptr_reg], src_reg — store `width` low bytes of src to memory pointed by ptr. */
static void emit_store_via_ptr(Buffer *b, int ptr, int src, int width) {
    src = peep_narrow_store_src(b, src, width);
    int sfk = spill_fwd_begin_keep();
    switch (width) {
    case 1: {
        uint8_t rex = 0x40 | ((src & 8) >> 1) | ((ptr & 8) >> 3);
        emit_byte(b, rex);
        emit_byte(b, 0x88);
        emit_modrm_indirect(b, src, ptr);
        break;
    }
    case 2:
        emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, src, ptr);
        emit_byte(b, 0x89);
        emit_modrm_indirect(b, src, ptr);
        break;
    case 4:
        if (src >= 8 || ptr >= 8) emit_rex_wrb(b, 0, src, ptr);
        emit_byte(b, 0x89);
        emit_modrm_indirect(b, src, ptr);
        break;
    case 8:
    default:
        emit_rex_wrb(b, 1, src, ptr);
        emit_byte(b, 0x89);
        emit_modrm_indirect(b, src, ptr);
        break;
    }
    spill_fwd_end_keep(sfk);
}

/* ModRM for [base+off]. Always uses a displacement (mod=01/10) so rbp
 * (rm=5) and a zero offset stay [rbp+0] rather than the RIP-relative encoding. */
static void emit_modrm_disp(Buffer *b, int reg_field, int base, int off) {
    int rm = base & 7;
    int mod = (off >= -128 && off <= 127) ? 1 : 2;
    if (rm == 4) {
        emit_modrm(b, mod, reg_field & 7, 4);
        emit_byte(b, 0x24);
    } else {
        emit_modrm(b, mod, reg_field & 7, rm);
    }
    if (mod == 1) emit_byte(b, (uint8_t)(off & 0xFF));
    else emit_int32(b, off);
}

/* Same width/signedness as emit_load_via_ptr / emit_store_via_ptr, but
 * addressed as [base+off] instead of [ptr].  Folds alloca ADDR+load/store
 * into a gcc-O0-style `mov eax, [rbp-4]`. */
static void emit_load_disp(Buffer *b, int dst, int base, int off, int width, int is_unsigned) {
    frame_base_off(&base, &off);
    int sf = spill_fwd_begin_dst(dst);
    switch (width) {
    case 1:
        emit_rex_wrb(b, 1, dst, base);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB6 : 0xBE);
        emit_modrm_disp(b, dst, base, off);
        break;
    case 2:
        emit_rex_wrb(b, 1, dst, base);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB7 : 0xBF);
        emit_modrm_disp(b, dst, base, off);
        break;
    case 4:
        /* gcc -O0 uses movl even for signed int; 32-bit ALU/cmp then
         * see a zero-extended eax, and IR_SEXT still emits movsxd. */
        emit_rex_if(b, 0, dst, 0, base);
        emit_byte(b, 0x8B);
        emit_modrm_disp(b, dst, base, off);
        break;
    case 8:
    default:
        emit_rex_wrb(b, 1, dst, base);
        emit_byte(b, 0x8B);
        emit_modrm_disp(b, dst, base, off);
        break;
    }
    spill_fwd_end_dst(sf, dst);
}

static void emit_store_disp(Buffer *b, int base, int src, int off, int width) {
    src = peep_narrow_store_src(b, src, width);
    frame_base_off(&base, &off);
    int sfk = spill_fwd_begin_keep();
    switch (width) {
    case 1: {
        uint8_t rex = 0x40 | ((src & 8) >> 1) | ((base & 8) >> 3);
        emit_byte(b, rex);
        emit_byte(b, 0x88);
        emit_modrm_disp(b, src, base, off);
        break;
    }
    case 2:
        emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, src, base);
        emit_byte(b, 0x89);
        emit_modrm_disp(b, src, base, off);
        break;
    case 4:
        if (src >= 8 || base >= 8) emit_rex_wrb(b, 0, src, base);
        emit_byte(b, 0x89);
        emit_modrm_disp(b, src, base, off);
        break;
    case 8:
    default:
        emit_rex_wrb(b, 1, src, base);
        emit_byte(b, 0x89);
        emit_modrm_disp(b, src, base, off);
        break;
    }
    spill_fwd_end_keep(sfk);
}

/* addl/subl/… $imm, off(%rbp) for 32-bit stack slots (gcc -O0 i++). */
static void emit_arith_imm32_disp(Buffer *b, int ext, int base, int32_t imm,
                                  int off) {
    frame_base_off(&base, &off);
    int sfk = spill_fwd_begin_keep();
    if (base >= 8) emit_byte(b, 0x41);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_modrm_disp(b, ext, base, off);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_modrm_disp(b, ext, base, off);
        emit_int32(b, imm);
    }
    spill_fwd_end_keep(sfk);
}

/* addl/xorl %src, off(%base) — 32-bit.  op: 0x01 add, 0x31 xor. */
static void emit_arith_r32_disp(Buffer *b, int op, int base, int src, int off) {
    frame_base_off(&base, &off);
    if (src >= 8 || base >= 8) emit_rex_wrb(b, 0, src, base);
    emit_byte(b, (uint8_t)op);
    emit_modrm_disp(b, src, base, off);
}

/* Group-1 ALU: op off(%base), %dst  (r, r/m = primary op + 2).
 * gcc -O0 `xor -0x8(%rbp), %eax` (fptr a^b both in frame). */
static void emit_arith_rm_disp(Buffer *b, uint8_t op, int dst, int base,
                               int off, int width) {
    frame_base_off(&base, &off);
    emit_rex_if(b, alu_w64(width), dst, 0, base);
    emit_byte(b, (uint8_t)(op + 2));
    emit_modrm_disp(b, dst, base, off);
}

static void emit_arith_rm_via_ptr(Buffer *b, uint8_t op, int dst, int ptr,
                                  int width) {
    emit_rex_if(b, alu_w64(width), dst, 0, ptr);
    emit_byte(b, (uint8_t)(op + 2));
    emit_modrm_indirect(b, dst, ptr);
}

/* op symb(%rip), %dst — fused ALU+LOAD of a local GADDR without ensure_ptr. */
static size_t emit_arith_rm_rip(Buffer *b, uint8_t op, int dst, int width) {
    emit_rex_if(b, alu_w64(width), dst, 0, 0);
    emit_byte(b, (uint8_t)(op + 2));
    emit_modrm(b, 0, dst & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

static void emit_arith_r_via_ptr(Buffer *b, uint8_t op, int ptr, int src,
                                 int width) {
    emit_rex_if(b, alu_w64(width), src, 0, ptr);
    emit_byte(b, op);
    emit_modrm_indirect(b, src, ptr);
}


/* LOCK prefix.  A stack temp for emit_byte(0xF0) can sit at -0x10(%rsp);
 * buffer_append's pushes then smash it (self-host: width in %bl → 0x04).
 * Append from .rodata instead. */
static void emit_lock_prefix(Buffer *b) {
    emit_byte(b, 0xF0);
}

/* lock <op> %src, (ptr) — full-barrier RMW.  `op` is the 16/32/64 form
 * (0x01 add, 0x09 or, 0x21 and, 0x31 xor); width 1 uses op & ~1. */
static void emit_lock_arith_r_via_ptr(Buffer *b, uint8_t op, int ptr, int src,
                                      int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (src >= 4 && src <= 7) || src >= 8 || ptr >= 8;
        if (need_rex) emit_rex_wrb(b, 0, src, ptr);
        emit_byte(b, (uint8_t)(op & ~1));
        emit_modrm_indirect(b, src, ptr);
        return;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), src, 0, ptr);
    emit_byte(b, op);
    emit_modrm_indirect(b, src, ptr);
}

/* lock xadd %reg, (ptr) — reg becomes the previous memory value. */
static void emit_lock_xadd_via_ptr(Buffer *b, int reg, int ptr, int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (reg >= 4 && reg <= 7) || reg >= 8 || ptr >= 8;
        if (need_rex) emit_rex_wrb(b, 0, reg, ptr);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xC0);
        emit_modrm_indirect(b, reg, ptr);
        return;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), reg, 0, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xC1);
    emit_modrm_indirect(b, reg, ptr);
}

/* lock cmpxchg %reg, (ptr) — expected in AL/AX/EAX/RAX. */
static void emit_lock_cmpxchg_via_ptr(Buffer *b, int reg, int ptr, int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (reg >= 4 && reg <= 7) || reg >= 8 || ptr >= 8;
        if (need_rex) emit_rex_wrb(b, 0, reg, ptr);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB0);
        emit_modrm_indirect(b, reg, ptr);
        return;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), reg, 0, ptr);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xB1);
    emit_modrm_indirect(b, reg, ptr);
}

/* lock orq $0, (%rsp) — gcc's __sync_synchronize / mfence substitute. */
static void emit_lock_or0_rsp(Buffer *b) {
    emit_lock_prefix(b);
    emit_byte(b, 0x48);
    emit_byte(b, 0x83);
    emit_byte(b, 0x0C); /* /1 OR, rm=SIB */
    emit_byte(b, 0x24); /* [rsp] */
    emit_byte(b, 0x00);
}


/* lock <op> %src, symb(%rip) — returns patch offset of disp32. */
static size_t emit_lock_arith_r_rip(Buffer *b, uint8_t op, int src, int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (src >= 4 && src <= 7) || src >= 8;
        if (need_rex) emit_rex_wrb(b, 0, src, 0);
        emit_byte(b, (uint8_t)(op & ~1));
        emit_modrm(b, 0, src & 7, 5);
        size_t patch = b->len;
        emit_int32(b, 0);
        return patch;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), src, 0, 0);
    emit_byte(b, op);
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* lock xadd %reg, symb(%rip) — returns patch offset of disp32. */
static size_t emit_lock_xadd_rip(Buffer *b, int reg, int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (reg >= 4 && reg <= 7) || reg >= 8;
        if (need_rex) emit_rex_wrb(b, 0, reg, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xC0);
        emit_modrm(b, 0, reg & 7, 5);
        size_t patch = b->len;
        emit_int32(b, 0);
        return patch;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), reg, 0, 0);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xC1);
    emit_modrm(b, 0, reg & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* lock cmpxchg %reg, symb(%rip) — expected in AL/AX/EAX/RAX. */
static size_t emit_lock_cmpxchg_rip(Buffer *b, int reg, int width) {
    emit_lock_prefix(b);
    if (width == 1) {
        int need_rex = (reg >= 4 && reg <= 7) || reg >= 8;
        if (need_rex) emit_rex_wrb(b, 0, reg, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB0);
        emit_modrm(b, 0, reg & 7, 5);
        size_t patch = b->len;
        emit_int32(b, 0);
        return patch;
    }
    if (width == 2) emit_byte(b, 0x66);
    emit_rex_if(b, alu_w64(width), reg, 0, 0);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xB1);
    emit_modrm(b, 0, reg & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* andb/orb/… $imm8, off(%base) — byte RMW (sieve bit clear, bitfields). */
static void emit_arith_imm8_disp(Buffer *b, int ext, int base, int32_t imm,
                                 int off) {
    frame_base_off(&base, &off);
    if (base >= 8) emit_byte(b, 0x41);
    emit_byte(b, 0x80);
    emit_modrm_disp(b, ext, base, off);
    emit_byte(b, (uint8_t)imm);
}

/* andb/orb/… %src8, off(%base).  op is the 32-bit form (0x01/0x09/…);
 * the byte opcode is op & ~1.  Force REX for SIL/DIL/BPL/SPL. */
static void emit_arith_r8_disp(Buffer *b, int op, int base, int src, int off) {
    frame_base_off(&base, &off);
    int need_rex = (src >= 4 && src <= 7) || src >= 8 || base >= 8;
    if (need_rex) emit_rex_wrb(b, 0, src, base);
    else if (base >= 8) emit_byte(b, 0x41);
    emit_byte(b, (uint8_t)(op & ~1));
    emit_modrm_disp(b, src, base, off);
}

/* andb/orb/… $imm8, symb(%rip). */
static size_t emit_arith_imm8_rip(Buffer *b, int ext, int32_t imm) {
    emit_byte(b, 0x80);
    emit_modrm(b, 0, ext, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    emit_byte(b, (uint8_t)imm);
    return patch;
}

/* andb/orb/… %src8, symb(%rip). */
static size_t emit_arith_r8_rip(Buffer *b, int op, int src) {
    int need_rex = (src >= 4 && src <= 7) || src >= 8;
    if (need_rex) emit_rex_if(b, 0, src, 0, 0);
    emit_byte(b, (uint8_t)(op & ~1));
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* andb/orb/… %src8, symb(index*scale) — R_X86_64_32S (sieve clear_prime). */
static size_t emit_arith_r8_abs32(Buffer *b, int op, int src, int index,
                                  int scale2) {
    uint8_t bop = (uint8_t)(op & ~1);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        int need_rex = (src >= 4 && src <= 7) || src >= 8 || index >= 8;
        if (need_rex)
            emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((index & 8) >> 3)));
        emit_byte(b, bop);
        emit_modrm(b, 2, src & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        int need_rex = (src >= 4 && src <= 7) || src >= 8 || idx >= 8;
        if (need_rex)
            emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((idx & 8) >> 2)));
        emit_byte(b, bop);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* test %reg8, mem8 — opcode 0x84 (gcc sieve bit test: test %maskb, mem). */
static void emit_test_r8_disp(Buffer *b, int base, int src, int off) {
    frame_base_off(&base, &off);
    int need_rex = (src >= 4 && src <= 7) || src >= 8 || base >= 8;
    if (need_rex) emit_rex_wrb(b, 0, src, base);
    emit_byte(b, 0x84);
    emit_modrm_disp(b, src, base, off);
}

static void emit_test_r8_via_ptr(Buffer *b, int ptr, int src) {
    int need_rex = (src >= 4 && src <= 7) || src >= 8 || ptr >= 8;
    if (need_rex) emit_rex_wrb(b, 0, src, ptr);
    emit_byte(b, 0x84);
    emit_modrm_indirect(b, src, ptr);
}

static void emit_test_r8_sib(Buffer *b, int base, int index, int scale2, int src,
                             int off) {
    /* Hand-rolled SIB: emit_modrm_sib_disp is defined later in this file. */
    frame_base_off(&base, &off);
    int need_rex = (src >= 4 && src <= 7) || src >= 8 || base >= 8 || index >= 8;
    if (need_rex)
        emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((index & 8) >> 2)
                               | ((base & 8) >> 3)));
    emit_byte(b, 0x84);
    int mod = (off == 0 && (base & 7) != 5) ? 0 : (off >= -128 && off <= 127) ? 1 : 2;
    emit_modrm(b, mod, src & 7, 4);
    emit_byte(b, (uint8_t)(((scale2 & 3) << 6) | ((index & 7) << 3) | (base & 7)));
    if (mod == 1) emit_byte(b, (uint8_t)off);
    else if (mod == 2) emit_int32(b, off);
}

static size_t emit_test_r8_abs32(Buffer *b, int src, int index, int scale2) {
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        int need_rex = (src >= 4 && src <= 7) || src >= 8 || index >= 8;
        if (need_rex)
            emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((index & 8) >> 3)));
        emit_byte(b, 0x84);
        emit_modrm(b, 2, src & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        int need_rex = (src >= 4 && src <= 7) || src >= 8 || idx >= 8;
        if (need_rex)
            emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((idx & 8) >> 2)));
        emit_byte(b, 0x84);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

static size_t emit_test_r8_rip(Buffer *b, int src) {
    int need_rex = (src >= 4 && src <= 7) || src >= 8;
    if (need_rex) emit_rex_if(b, 0, src, 0, 0);
    emit_byte(b, 0x84);
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* andb/orb/… $imm8, symb(index*scale) — R_X86_64_32S. */
static size_t emit_arith_imm8_abs32(Buffer *b, int ext, int32_t imm, int index,
                                    int scale2) {
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        if (index >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0x80);
        emit_modrm(b, 2, ext, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        if (idx >= 8) emit_byte(b, 0x42);
        emit_byte(b, 0x80);
        emit_modrm(b, 0, ext, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    emit_byte(b, (uint8_t)imm);
    return patch;
}

/* add/xor/and/or/sub {w,l} $imm, symb(index*scale) — width 2 or 4.
 * Returns the disp32 patch offset (immediate follows). */
static size_t emit_arith_imm_abs32(Buffer *b, int ext, int32_t imm, int index,
                                   int scale2, int width) {
    if (width == 1)
        return emit_arith_imm8_abs32(b, ext, imm, index, scale2);
    if (width != 2) width = 4;
    int imm8 = (imm >= -128 && imm <= 127);
    if (width == 2) emit_byte(b, 0x66);
    uint8_t opc = imm8 ? 0x83 : 0x81;
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        if (index >= 8) emit_byte(b, 0x41);
        emit_byte(b, opc);
        emit_modrm(b, 2, ext, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        if (idx >= 8) emit_byte(b, 0x42);
        emit_byte(b, opc);
        emit_modrm(b, 0, ext, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    if (imm8)
        emit_byte(b, (uint8_t)imm);
    else if (width == 2) {
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
    } else
        emit_int32(b, imm);
    return patch;
}

/* add/xor/and/or/sub {w,l} %src, symb(index*scale) — width 2 or 4. */
static size_t emit_arith_r_abs32(Buffer *b, int op, int src, int index,
                                 int scale2, int width) {
    if (width == 1)
        return emit_arith_r8_abs32(b, op, src, index, scale2);
    if (width == 2) emit_byte(b, 0x66);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, 0, src, 0, index);
        emit_byte(b, (uint8_t)op);
        emit_modrm(b, 2, src & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, 0, src, idx, 0);
        emit_byte(b, (uint8_t)op);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* addw/xorw $imm, off(%base) */
static void emit_arith_imm16_disp(Buffer *b, int ext, int base, int32_t imm,
                                  int off) {
    frame_base_off(&base, &off);
    int imm8 = (imm >= -128 && imm <= 127);
    emit_byte(b, 0x66);
    if (base >= 8) emit_byte(b, 0x41);
    emit_byte(b, imm8 ? 0x83 : 0x81);
    emit_modrm_disp(b, ext, base, off);
    if (imm8)
        emit_byte(b, (uint8_t)imm);
    else {
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
    }
}

/* addw/xorw %src, off(%base) */
static void emit_arith_r16_disp(Buffer *b, int op, int base, int src, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0x66);
    if (src >= 8 || base >= 8) emit_rex_wrb(b, 0, src, base);
    emit_byte(b, (uint8_t)op);
    emit_modrm_disp(b, src, base, off);
}

/* addw/xorw $imm, symb(%rip) */
static size_t emit_arith_imm16_rip(Buffer *b, int ext, int32_t imm) {
    int imm8 = (imm >= -128 && imm <= 127);
    emit_byte(b, 0x66);
    emit_byte(b, imm8 ? 0x83 : 0x81);
    emit_modrm(b, 0, ext, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    if (imm8)
        emit_byte(b, (uint8_t)imm);
    else {
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
    }
    return patch;
}

/* addw/xorw %src, symb(%rip) */
static size_t emit_arith_r16_rip(Buffer *b, int op, int src) {
    emit_byte(b, 0x66);
    emit_rex_if(b, 0, src, 0, 0);
    emit_byte(b, (uint8_t)op);
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* addq/subq $imm, off(%base).  imm32 is sign-extended (gcc -O0 i++). */
static void emit_arith_imm64_disp(Buffer *b, int ext, int base, int32_t imm,
                                  int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, 0, base);
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_modrm_disp(b, ext, base, off);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_modrm_disp(b, ext, base, off);
        emit_int32(b, imm);
    }
}

static void emit_arith_imm_disp_w(Buffer *b, int ext, int base, int32_t imm,
                                  int off, int width) {
    frame_base_off(&base, &off);
    if (width == 1)
        emit_arith_imm8_disp(b, ext, base, imm, off);
    else if (width == 2)
        emit_arith_imm16_disp(b, ext, base, imm, off);
    else if (width == 8)
        emit_arith_imm64_disp(b, ext, base, imm, off);
    else
        emit_arith_imm32_disp(b, ext, base, imm, off);
}

static void emit_arith_r64_disp(Buffer *b, int op, int base, int src, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, src, base);
    emit_byte(b, (uint8_t)op);
    emit_modrm_disp(b, src, base, off);
}

static void emit_arith_r_disp_w(Buffer *b, int op, int base, int src, int off,
                                int width) {
    frame_base_off(&base, &off);
    if (width == 1)
        emit_arith_r8_disp(b, op, base, src, off);
    else if (width == 2)
        emit_arith_r16_disp(b, op, base, src, off);
    else if (width == 8)
        emit_arith_r64_disp(b, op, base, src, off);
    else
        emit_arith_r32_disp(b, op, base, src, off);
}

/* movl/movb $imm, symb(%rip) — returns patch offset of the disp32. */
static size_t emit_store_imm_rip(Buffer *b, int32_t imm, int width) {
    size_t patch;
    if (width == 1) {
        emit_byte(b, 0xC6);
        emit_modrm(b, 0, 0, 5);
        patch = b->len;
        emit_int32(b, 0);
        emit_byte(b, (uint8_t)imm);
    } else {
        /* width 4 (and small width-8 via sign-ext imm32) */
        emit_byte(b, 0xC7);
        emit_modrm(b, 0, 0, 5);
        patch = b->len;
        emit_int32(b, 0);
        emit_int32(b, imm);
    }
    return patch;
}

/* addl/xorl $imm, symb(%rip) — returns patch offset of the disp32. */
static size_t emit_arith_imm32_rip(Buffer *b, int ext, int32_t imm) {
    size_t patch;
    if (imm >= -128 && imm <= 127) {
        emit_byte(b, 0x83);
        emit_modrm(b, 0, ext, 5);
        patch = b->len;
        emit_int32(b, 0);
        emit_byte(b, (uint8_t)imm);
    } else {
        emit_byte(b, 0x81);
        emit_modrm(b, 0, ext, 5);
        patch = b->len;
        emit_int32(b, 0);
        emit_int32(b, imm);
    }
    return patch;
}

/* addl/xorl %src, symb(%rip) — returns patch offset of the disp32. */
static size_t emit_arith_r32_rip(Buffer *b, int op, int src) {
    emit_rex_if(b, 0, src, 0, 0);
    emit_byte(b, (uint8_t)op);
    emit_modrm(b, 0, src & 7, 5);
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* mov{b,w,l,q} $imm, off(%base) — gcc -O0 form for storing a constant. */
static void emit_store_imm_disp(Buffer *b, int base, int32_t imm, int off,
                                int width) {
    frame_base_off(&base, &off);
    switch (width) {
    case 1: {
        if (base >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC6);
        emit_modrm_disp(b, 0, base, off);
        emit_byte(b, (uint8_t)imm);
        break;
    }
    case 2:
        emit_byte(b, 0x66);
        if (base >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC7);
        emit_modrm_disp(b, 0, base, off);
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
        break;
    case 4:
        if (base >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC7);
        emit_modrm_disp(b, 0, base, off);
        emit_int32(b, imm);
        break;
    case 8:
    default:
        /* movq $imm32, mem sign-extends — fine for small constants. */
        emit_rex_wrb(b, 1, 0, base);
        emit_byte(b, 0xC7);
        emit_modrm_disp(b, 0, base, off);
        emit_int32(b, imm);
        break;
    }
}

/* mov{b,w,l,q} $imm, (ptr) — constant store through a GP-held pointer.
 * Uses emit_modrm_indirect so rbp/r13 get disp0 and rsp/r12 get SIB,
 * matching gcc -O1 `movb $0xff, (%rax)` on pointer IVs. */
static void emit_store_imm_via_ptr(Buffer *b, int ptr, int32_t imm, int width) {
    switch (width) {
    case 1: {
        if (ptr >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC6);
        emit_modrm_indirect(b, 0, ptr);
        emit_byte(b, (uint8_t)imm);
        break;
    }
    case 2:
        emit_byte(b, 0x66);
        if (ptr >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC7);
        emit_modrm_indirect(b, 0, ptr);
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
        break;
    case 4:
        if (ptr >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC7);
        emit_modrm_indirect(b, 0, ptr);
        emit_int32(b, imm);
        break;
    case 8:
    default:
        /* movq $imm32, mem sign-extends — fine for small constants. */
        emit_rex_wrb(b, 1, 0, ptr);
        emit_byte(b, 0xC7);
        emit_modrm_indirect(b, 0, ptr);
        emit_int32(b, imm);
        break;
    }
}

static void emit_sse_load_disp(Buffer *b, int dst, int base, int off, int is_float) {
    frame_base_off(&base, &off);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_disp(b, dst, base, off);
}

/* movups xmm, [base+off] / [base+off], xmm — 16-byte unaligned. */
static void emit_movups_load_disp(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_disp(b, dst, base, off);
}
static void emit_movups_store_disp(Buffer *b, int base, int src, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, src, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_disp(b, src, base, off);
}

static void emit_sse_store_disp(Buffer *b, int base, int src, int off, int is_float) {
    frame_base_off(&base, &off);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_wrb(b, 0, src, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_disp(b, src, base, off);
}

static void emit_x87_fldt_disp(Buffer *b, int base, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0xDB);
    emit_modrm_disp(b, 5, base, off);
}

static void emit_x87_fstpt_disp(Buffer *b, int base, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0xDB);
    emit_modrm_disp(b, 7, base, off);
}

/* Load from [ptr_reg] into dst_reg. If width < 8, sign/zero-extend. */
static void emit_load_via_ptr(Buffer *b, int dst, int ptr, int width, int is_unsigned) {
    int sf = spill_fwd_begin_dst(dst);
    switch (width) {
    case 1:
        emit_rex_wrb(b, 1, dst, ptr);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB6 : 0xBE);
        emit_modrm_indirect(b, dst, ptr);
        break;
    case 2:
        emit_rex_wrb(b, 1, dst, ptr);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB7 : 0xBF);
        emit_modrm_indirect(b, dst, ptr);
        break;
    case 4:
        emit_rex_if(b, 0, dst, 0, ptr);
        emit_byte(b, 0x8B);
        emit_modrm_indirect(b, dst, ptr);
        break;
    case 8:
    default:
        emit_rex_wrb(b, 1, dst, ptr);
        emit_byte(b, 0x8B);
        emit_modrm_indirect(b, dst, ptr);
        break;
    }
    spill_fwd_end_dst(sf, dst);
}

/* SIB [base+index*2^scale+off].  r13/rbp (rm=5) always take a disp. */
static void emit_modrm_sib_disp(Buffer *b, int reg_field, int base, int index,
                                int scale2, int off) {
    int rm_b = base & 7;
    int mod;
    if (off == 0 && rm_b != 5) mod = 0;
    else if (off >= -128 && off <= 127) mod = 1;
    else mod = 2;
    emit_modrm(b, mod, reg_field, 4);
    emit_byte(b, (uint8_t)(((scale2 & 3) << 6) | ((index & 7) << 3) | rm_b));
    if (mod == 1) emit_byte(b, (uint8_t)(off & 0xFF));
    else if (mod == 2) emit_int32(b, off);
}


static void emit_load_sib(Buffer *b, int dst, int base, int index, int scale2,
                          int off, int width, int is_unsigned) {
    frame_base_off(&base, &off);
    int sf = spill_fwd_begin_dst(dst);
    switch (width) {
    case 1:
        emit_rex_if(b, 1, dst, index, base);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB6 : 0xBE);
        emit_modrm_sib_disp(b, dst, base, index, scale2, off);
        break;
    case 2:
        emit_rex_if(b, 1, dst, index, base);
        emit_byte(b, 0x0F);
        emit_byte(b, is_unsigned ? 0xB7 : 0xBF);
        emit_modrm_sib_disp(b, dst, base, index, scale2, off);
        break;
    case 4:
        emit_rex_if(b, 0, dst, index, base);
        emit_byte(b, 0x8B);
        emit_modrm_sib_disp(b, dst, base, index, scale2, off);
        break;
    case 8:
    default:
        emit_rex_if(b, 1, dst, index, base);
        emit_byte(b, 0x8B);
        emit_modrm_sib_disp(b, dst, base, index, scale2, off);
        break;
    }
    spill_fwd_end_dst(sf, dst);
}

static void emit_store_sib(Buffer *b, int base, int index, int scale2,
                           int off, int src, int width) {
    src = peep_narrow_store_src(b, src, width);
    frame_base_off(&base, &off);
    int sfk = spill_fwd_begin_keep();
    switch (width) {
    case 1: {
        uint8_t rex = 0x40 | ((src & 8) >> 1) | ((index & 8) >> 2) | ((base & 8) >> 3);
        emit_byte(b, rex);
        emit_byte(b, 0x88);
        emit_modrm_sib_disp(b, src, base, index, scale2, off);
        break;
    }
    case 2:
        emit_byte(b, 0x66);
        emit_rex_if(b, 0, src, index, base);
        emit_byte(b, 0x89);
        emit_modrm_sib_disp(b, src, base, index, scale2, off);
        break;
    case 4:
        emit_rex_if(b, 0, src, index, base);
        emit_byte(b, 0x89);
        emit_modrm_sib_disp(b, src, base, index, scale2, off);
        break;
    case 8:
    default:
        emit_rex_if(b, 1, src, index, base);
        emit_byte(b, 0x89);
        emit_modrm_sib_disp(b, src, base, index, scale2, off);
        break;
    }
    spill_fwd_end_keep(sfk);
}

/* movsd/ss xmm, [base+index*2^scale+off] — gcc -O0 stack-array float load. */
static void emit_sse_load_sib(Buffer *b, int dst, int base, int index, int scale2,
                              int off, int is_float) {
    frame_base_off(&base, &off);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_if(b, 0, dst, index, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x10);
    emit_modrm_sib_disp(b, dst, base, index, scale2, off);
}

static void emit_sse_store_sib(Buffer *b, int base, int index, int scale2,
                               int off, int src, int is_float) {
    frame_base_off(&base, &off);
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    emit_rex_if(b, 0, src, index, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x11);
    emit_modrm_sib_disp(b, src, base, index, scale2, off);
}


/* movss/sd xmm, symb(,%index,scale) — R_X86_64_32S like emit_load_abs32. */
static size_t emit_sse_load_abs32(Buffer *b, int dst, int index, int scale2,
                                  int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, 0, dst, 0, index);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x10);
        emit_modrm(b, 2, dst & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, 0, dst, idx, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x10);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

static size_t emit_sse_store_abs32(Buffer *b, int src, int index, int scale2,
                                   int is_float) {
    emit_byte(b, is_float ? 0xF3 : 0xF2);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, 0, src, 0, index);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x11);
        emit_modrm(b, 2, src & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, 0, src, idx, 0);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x11);
        emit_modrm(b, 0, src & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* Absolute + index addressing for local globals (gcc -O0 -fno-pic):
 *   movzx dst, symb(%index)           scale2 == 0
 *   movzx dst, symb(,%index,2^scale2) scale2 != 0
 *   movzx dst, symb                   index < 0
 * Returns the disp32 patch offset; caller records R_X86_64_32S. */
/* lea dst, symb(%index) / symb(,%index,2^scale2) / symb — same forms as
 * emit_load_abs32 but with opcode 8D.  Returns disp32 patch offset. */
static size_t emit_lea_abs32(Buffer *b, int dst, int index, int scale2) {
    int sf = spill_fwd_begin_dst(dst);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        emit_rex_if(b, 1, dst, 0, index);
        emit_byte(b, 0x8D);
        emit_modrm(b, 2, dst & 7, index & 7);
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        emit_rex_if(b, 1, dst, idx, 0);
        emit_byte(b, 0x8D);
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    spill_fwd_end_dst(sf, dst);
    return patch;
}

static size_t emit_load_abs32(Buffer *b, int dst, int index, int scale2,
                              int width, int is_unsigned) {
    /* Unsigned byte/word: movzbl/movzwl (no REX.W) like gcc -O0; writing
     * a 32-bit dest zero-extends into the 64-bit home.  Signed byte/word
     * loads always use movsbq/movswq, matching emit_load_rip_w and
     * emit_load_disp.  Narrowing to movsbl/movswl when the SSA dest is
     * 1-4 bytes leaves the upper 32 bits zero, which is wrong when that
     * value is later used as i64 (e.g. (unsigned long long)(signed char)). */
    int sf = spill_fwd_begin_dst(dst);
    int op_w = (width == 1 || width == 2) ? (is_unsigned ? 0 : 1)
                                          : (width >= 8 ? 1 : 0);
    uint8_t op = 0x8B;
    if (width == 1) op = is_unsigned ? 0xB6 : 0xBE;
    else if (width == 2) op = is_unsigned ? 0xB7 : 0xBF;
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        /* [index + disp32] */
        if (width == 1 || width == 2) {
            emit_rex_if(b, op_w, dst, 0, index);
            emit_byte(b, 0x0F);
            emit_byte(b, op);
        } else {
            emit_rex_if(b, op_w, dst, 0, index);
            emit_byte(b, op);
        }
        emit_modrm(b, 2, dst & 7, index & 7);
    } else {
        /* SIB with base=none: [index*scale + disp32] or [disp32] */
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        if (width == 1 || width == 2) {
            emit_rex_if(b, op_w, dst, idx, 0);
            emit_byte(b, 0x0F);
            emit_byte(b, op);
        } else {
            emit_rex_if(b, op_w, dst, idx, 0);
            emit_byte(b, op);
        }
        emit_modrm(b, 0, dst & 7, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    spill_fwd_end_dst(sf, dst);
    return patch;
}

/* mov{b,l} $imm, symb(index*scale) — R_X86_64_32S patch at disp. */
static size_t emit_store_imm_abs32(Buffer *b, int32_t imm, int index,
                                   int scale2, int width) {
    if (width != 1 && width != 4) width = 4;
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        if (width == 1) {
            if (index >= 8) emit_byte(b, 0x41);
            emit_byte(b, 0xC6);
            emit_modrm(b, 2, 0, index & 7);
            size_t patch = b->len;
            emit_int32(b, 0);
            emit_byte(b, (uint8_t)imm);
            return patch;
        }
        if (index >= 8) emit_byte(b, 0x41);
        emit_byte(b, 0xC7);
        emit_modrm(b, 2, 0, index & 7);
        size_t patch = b->len;
        emit_int32(b, 0);
        emit_int32(b, imm);
        return patch;
    }
    int idx = index < 0 ? 4 : index;
    int sc = index < 0 ? 0 : (scale2 & 3);
    if (width == 1) {
        if (idx >= 8) emit_byte(b, 0x42); /* REX.X */
        emit_byte(b, 0xC6);
        emit_modrm(b, 0, 0, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
        size_t patch = b->len;
        emit_int32(b, 0);
        emit_byte(b, (uint8_t)imm);
        return patch;
    }
    if (idx >= 8) emit_byte(b, 0x42);
    emit_byte(b, 0xC7);
    emit_modrm(b, 0, 0, 4);
    emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
    size_t patch = b->len;
    emit_int32(b, 0);
    emit_int32(b, imm);
    return patch;
}

static size_t emit_store_abs32(Buffer *b, int src, int index, int scale2,
                               int width) {
    src = peep_narrow_store_src(b, src, width);
    if (index >= 0 && scale2 == 0 && (index & 7) != 4) {
        switch (width) {
        case 1: {
            uint8_t rex = 0x40 | ((src & 8) >> 1) | ((index & 8) >> 3);
            emit_byte(b, rex);
            emit_byte(b, 0x88);
            emit_modrm(b, 2, src & 7, index & 7);
            break;
        }
        case 2:
            emit_byte(b, 0x66);
            emit_rex_if(b, 0, src, 0, index);
            emit_byte(b, 0x89);
            emit_modrm(b, 2, src & 7, index & 7);
            break;
        case 4:
            emit_rex_if(b, 0, src, 0, index);
            emit_byte(b, 0x89);
            emit_modrm(b, 2, src & 7, index & 7);
            break;
        case 8:
        default:
            emit_rex_if(b, 1, src, 0, index);
            emit_byte(b, 0x89);
            emit_modrm(b, 2, src & 7, index & 7);
            break;
        }
    } else {
        int idx = index < 0 ? 4 : index;
        int sc = index < 0 ? 0 : (scale2 & 3);
        switch (width) {
        case 1: {
            uint8_t rex = 0x40 | ((src & 8) >> 1) | ((idx & 8) >> 2);
            emit_byte(b, rex);
            emit_byte(b, 0x88);
            emit_modrm(b, 0, src & 7, 4);
            emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
            break;
        }
        case 2:
            emit_byte(b, 0x66);
            emit_rex_if(b, 0, src, idx, 0);
            emit_byte(b, 0x89);
            emit_modrm(b, 0, src & 7, 4);
            emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
            break;
        case 4:
            emit_rex_if(b, 0, src, idx, 0);
            emit_byte(b, 0x89);
            emit_modrm(b, 0, src & 7, 4);
            emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
            break;
        case 8:
        default:
            emit_rex_if(b, 1, src, idx, 0);
            emit_byte(b, 0x89);
            emit_modrm(b, 0, src & 7, 4);
            emit_byte(b, (uint8_t)((sc << 6) | ((idx & 7) << 3) | 5));
            break;
        }
    }
    size_t patch = b->len;
    emit_int32(b, 0);
    return patch;
}

/* movsx reg64, reg_small — sign-extend a register's low `src_w` bytes. */
/* movsxd dst64, dword [base+off] — fused SEXT of a 32-bit frame load. */
static void emit_movsxd_disp(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, dst, base);
    emit_byte(b, 0x63);
    emit_modrm_disp(b, dst, base, off);
}

static void emit_movsx_rr(Buffer *b, int dst, int src, int src_w) {
    if (src_w == 4) {
        /* movsxd dst64, src32 */
        emit_rex_wrb(b, 1, dst, src);
        emit_byte(b, 0x63);
        emit_modrm(b, 3, dst, src);
    } else if (src_w == 2) {
        emit_rex_wrb(b, 1, dst, src);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xBF);
        emit_modrm(b, 3, dst, src);
    } else if (src_w == 1) {
        emit_rex_wrb(b, 1, dst, src);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xBE);
        emit_modrm(b, 3, dst, src);
    } else {
        /* No-op: already 64-bit. */
        if (dst != src) emit_mov_rr(b, dst, src);
    }
}

/* movzx reg64, reg_small — zero-extend. */
static void emit_movzx_rr(Buffer *b, int dst, int src, int src_w) {
    if (src_w == 4) {
        /* mov dst32, src32 — auto zero-extends to 64. */
        if (dst >= 8 || src >= 8) emit_rex_wrb(b, 0, src, dst);
        emit_byte(b, 0x89);
        emit_modrm(b, 3, src, dst);
    } else if (src_w == 2) {
        emit_rex_wrb(b, 1, dst, src);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB7);
        emit_modrm(b, 3, dst, src);
    } else if (src_w == 1) {
        emit_rex_wrb(b, 1, dst, src);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB6);
        emit_modrm(b, 3, dst, src);
    } else {
        if (dst != src) emit_mov_rr(b, dst, src);
    }
}

/* movzbl/movzwl without REX.W (gcc style).  Byte forms need REX (W=0) for
 * sil/dil/bpl/spl so ModRM does not encode AH/CH/DH/BH. */
static void emit_movzbl_rr(Buffer *b, int dst, int src, int src_w) {
    if (src_w == 2) {
        emit_rex_if(b, 0, dst, 0, src);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB7);
        emit_modrm(b, 3, dst, src);
    } else {
        int R = (dst >> 3) & 1;
        int B = (src >> 3) & 1;
        if (R || B || src >= 4)
            emit_byte(b, (uint8_t)(0x40 | (R << 2) | B));
        emit_byte(b, 0x0F);
        emit_byte(b, 0xB6);
        emit_modrm(b, 3, dst, src);
    }
}

/* Mask (extend) a register's low `width` bytes to 64 bits.
 * For unsigned values this is zero-extension; for signed values it is
 * sign-extension so that subsequent 64-bit comparisons (CBR) see the
 * correct signed value.  No-op for width==8. */
static void mask_to_width(Buffer *b, int reg, int width, int is_unsigned) {
    if (width >= 8 || width <= 0) return;
    if (is_unsigned)
        emit_movzx_rr(b, reg, reg, width);
    else
        emit_movsx_rr(b, reg, reg, width);
}

/* 32-bit ops already zero-extend to 64.  Width 1/2 still need an explicit
 * extend so later compares see the right high bits. */
static void mask_after_alu(Buffer *b, int reg, int width, int is_unsigned) {
    if (width >= 4 || width <= 0) return;
    mask_to_width(b, reg, width, is_unsigned);
}

/* ================================================================== */
/* Old-style stack-slot helpers (ra == NULL fallback)                  */
/* ================================================================== */

static int old_slot(int v) { return -(8 * (v + 1)); }

static void old_load(Buffer *b, int v, int reg) {
    int off = old_slot(v);
    int base = REG_RBP;
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, reg, base);
    emit_byte(b, 0x8B);
    emit_modrm_disp(b, reg, base, off);
}

static void old_store(Buffer *b, int v, int reg) {
    int off = old_slot(v);
    int base = REG_RBP;
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, reg, base);
    emit_byte(b, 0x89);
    emit_modrm_disp(b, reg, base, off);
}

/* ================================================================== */
/* RA-aware value helpers                                              */
/* ================================================================== */

/* True if SSA value `v` is a float (TY_FLOAT) value in this function.  Used
 * to pick the XMM register file (and XMM ABI slots) for float params, args,
 * and results.  Mirrors the helper in regalloc.c. */
static int value_is_float_class(const IRFunction *fn, int v) {
    if (v < 0) return 0;
    if (!fn->value_is_float || fn->value_meta_cap <= 0) return 0;
    if (v >= fn->value_meta_cap) return 0;
    return fn->value_is_float[v];
}

/* True if SSA value `v` is a long double (TY_FLOAT width 16).  Long doubles
 * are NOT kept in XMM registers — they live in dedicated 16-byte stack slots
 * (ld_off[v]) and move through x87 st0.  This predicate gates the x87 path. */
static int value_is_ld(const IRFunction *fn, int v) {
    if (!value_is_float_class(fn, v)) return 0;
    if (!fn->value_width || fn->value_meta_cap <= 0) return 0;
    if (v >= fn->value_meta_cap) return 0;
    /* 4 = 16-byte SSE vector (one XMM).  Long double is kind 1 + width 16. */
    if (fn->value_is_float[v] == 4) return 0;
    return fn->value_width[v] == 16;
}

/* Byte width recorded for SSA value `v` (0 when unknown). */
static int value_width_of(const IRFunction *fn, int v) {
    if (v < 0) return 0;
    if (!fn->value_width || fn->value_meta_cap <= 0) return 0;
    if (v >= fn->value_meta_cap) return 0;
    return fn->value_width[v];
}

/* True if SSA value `v` is a 16-byte vector in one XMM (SSE+SSEUP). */
static int value_is_xmm16(const IRFunction *fn, int v) {
    return value_is_float_class(fn, v) && !value_is_ld(fn, v)
        && value_width_of(fn, v) == 16;
}

/* Packed SSE/AVX vector width in bytes: 16 (XMM) or 32 (YMM).  0 if scalar. */
static int value_vec_bytes(const IRFunction *fn, int v) {
    if (!value_is_float_class(fn, v) || value_is_ld(fn, v)) return 0;
    int w = value_width_of(fn, v);
    if (w == 16 || w == 32 || w == 64) return w;
    return 0;
}

static int vec_nslots(int vec_bytes, int is_ld) {
    if (is_ld) return 2;
    if (vec_bytes >= 64) return 8;
    if (vec_bytes >= 32) return 4;
    if (vec_bytes >= 16) return 2;
    return 1;
}

/* Microsoft x64 gives every argument one 8-byte home.  A vector that does
 * not fit in XMM0–XMM3 is the exception: it occupies its full width on the
 * stack, 16-byte aligned, so the caller and the callee describe one slot. */
static int win64_stack_slots(int is_float, int vecb) {
    if (is_float && vecb >= 16) return vec_nslots(vecb, 0);
    return 1;
}

static void stack_idx_align(int *idx, int align) {
    if (align < 16 || !idx) return;
    int slots = align / 8;
    if (slots <= 1) return;
    if (*idx % slots)
        *idx += slots - (*idx % slots);
}

static int flags_stack_align(unsigned char flags, int vec_bytes, int align16) {
    int al = 8;
    if (flags & CALL_ARG_ALIGN64) al = 64;
    else if (flags & CALL_ARG_ALIGN32) al = 32;
    else if (flags & CALL_ARG_ALIGN16) al = 16;
    if (align16 >= 16 && align16 > al) al = align16;
    else if (align16 == 1 && al < 16) al = 16;
    if (vec_bytes >= 64 && al < 64) al = 64;
    else if (vec_bytes >= 32 && al < 32) al = 32;
    else if (vec_bytes >= 16 && al < 16) al = 16;
    return al;
}

static int param_is_mem_blob(const IRInst *pi) {
    return pi && pi->force_stack && pi->alloca_bytes > 0;
}

static int call_arg_blob_bytes(const IRInst *inst, int k) {
    if (!inst->call_arg_on_stack || !(inst->call_arg_on_stack[k] & CALL_ARG_BLOB))
        return 0;
    if (inst->call_arg_nbytes && inst->call_arg_nbytes[k] > 0)
        return inst->call_arg_nbytes[k];
    return 1;
}

/* Copy `nbytes` from SSA pointer `src_v` onto [dst_base+dst_off].
 * Saves RSI/RDI/RCX so a later SysV GP arg whose home is those
 * registers survives the copy.  DF is cleared. */
static void emit_memcpy_to_addr(Buffer *b, int dst_base, int dst_off,
                                int src_v, const RAResult *ra, int nbytes) {
    if (nbytes <= 0) return;
    emit_push_r(b, REG_RSI);
    emit_push_r(b, REG_RDI);
    emit_push_r(b, REG_RCX);
    ensure_reg(b, src_v, REG_RSI, ra);
    if (dst_base == REG_RSP)
        dst_off += 24;
    emit_rex_wrb(b, 1, REG_RDI, dst_base);
    emit_byte(b, 0x8D);
    emit_modrm_disp(b, REG_RDI, dst_base, dst_off);
    emit_mov_imm32(b, REG_RCX, nbytes);
    emit_byte(b, 0xFC);
    emit_byte(b, 0xF3);
    emit_byte(b, 0xA4);
    emit_pop_r(b, REG_RCX);
    emit_pop_r(b, REG_RDI);
    emit_pop_r(b, REG_RSI);
}

/* Materialize the address of long-double value `v`'s 16-byte slot into GP
 * register `reg`.  ld_off[v] is the rbp-relative offset assigned in the
 * prologue (negative for locals/results, positive for stack-passed params). */
static void emit_ld_addr(Buffer *b, int reg, int ld_off) {
    emit_lea_rbp(b, reg, ld_off);
}

/* Ensure value `v` is in `dst_reg`.  Emits mov or load as needed. */
/* SSA value currently living in RAX via leave_in_rax (ret_only chain). */
static int g_rax_holder = -1;

/* Incoming ABI register that still holds a GP param because the prologue
 * copy into its allocated home was skipped (RDX/RCX are scratch and not
 * allocatable, so the home is often r10/r11). -1 = no alias. */
static int *g_param_arrival = NULL;
static int g_param_arrival_n = 0;

static int param_arrival_reg(IRValue v) {
    if (!g_param_arrival || v < 0 || v >= g_param_arrival_n) return -1;
    return g_param_arrival[v];
}

static void ensure_reg(Buffer *b, int v, int dst_reg, const RAResult *ra) {
    if (!ra || v < 0 || v >= ra->num_values) {
        /* Fallback: old stack-slot path. */
        old_load(b, v, dst_reg);
        return;
    }
    /* leave_in_rax may park the SSA value in RAX while ra->reg still names
     * the allocator home — prefer the live RAX copy. */
    if (v == g_rax_holder) {
        if (dst_reg == REG_RAX) return;
        emit_mov_rr(b, dst_reg, REG_RAX);
        return;
    }
    if (v == trunc_fwd_v && trunc_fwd_reg >= 0) {
        if (dst_reg == trunc_fwd_reg) return;
        emit_mov_rr(b, dst_reg, trunc_fwd_reg);
        return;
    }
    int vr = ra->reg[v];
    if (vr == dst_reg) return;
    if (vr >= 0 && vr < 16) {
        emit_mov_rr(b, dst_reg, vr);
    } else if (ra->remat && ra->remat[v] == 2 && ra->remat_base
               && curr_fn && curr_out) {
        /* Local IR_GADDR: lea symb(%rip) (or GOT load if somehow external). */
        int di = ra->remat_base[v];
        if (di >= 0 && (size_t)di < curr_fn->insts.len) {
            const IRInst *d = &curr_fn->insts.data[di];
            if (d->op == IR_GADDR && d->call_name) {
                int gsym = emit_module_find_symbol(curr_out, d->call_name);
                int defined_here = (gsym >= 0
                                    && curr_out->syms[gsym].shndx != SECT_UNDEF);
                if (defined_here) {
                    size_t patch = emit_lea_rip(b, dst_reg);
                    emit_module_add_reloc(curr_out, patch, R_X86_64_PC32,
                                          gsym, -4);
                } else {
                    if (gsym < 0)
                        gsym = emit_module_add_undefined(curr_out, d->call_name);
                    size_t patch = emit_load_rip(b, dst_reg);
                    emit_module_add_reloc(curr_out, patch, R_X86_64_GOTPCREL,
                                          gsym, -4);
                }
            }
        }
    } else if (ra->remat && ra->remat[v] == 1 && ra->remat_base) {
        /* ADD(param,imm) remat: lea disp(%param_home), %dst */
        int base_v = ra->remat_base[v];
        int ph = (base_v >= 0 && base_v < ra->num_values) ? ra->reg[base_v] : -1;
        if (ph >= 0 && ph < 16)
            emit_lea_reg_disp(b, dst_reg, ph, (int32_t)ra->remat_imm[v], 8);
    } else if (ra->remat && ra->remat[v] == 3) {
        /* Stack-incoming PARAM: reload from ABI slot (rbp+16+8*k /
         * rsp-relative when omit-fp).  Width 8 matches the ABI slot;
         * 32-bit uses zero-extend via the low half. */
        emit_load_disp(b, dst_reg, REG_RBP, (int)ra->remat_imm[v], 8, 1);
    } else if (ra->remat && ra->remat[v]) {
        if (ra->remat[v] <= 4)
            emit_mov_imm32(b, dst_reg, (int32_t)ra->remat_imm[v]);
        else
            emit_mov_imm64(b, dst_reg, ra->remat_imm[v]);
    } else if (ra->spill_slot[v] >= 0) {
        emit_load_spill(b, dst_reg, spill_offset(ra->spill_slot[v]));
    }
    /* else remat-only with no recipe: leave dst; caller must remat. */
}

/* Store to value v's spill slot if v is spilled (no-op if in register). */
static void spill_if_needed(Buffer *b, int v, int src_reg, const RAResult *ra) {
    if (!ra || v < 0 || v >= ra->num_values) {
        old_store(b, v, src_reg);
        return;
    }
    if (ra->reg[v] >= 0 && ra->reg[v] < 16) return;
    if (ra->spill_slot[v] < 0) return;
    emit_store_spill(b, src_reg, spill_offset(ra->spill_slot[v]));
}

static int gp_home(const RAResult *ra, IRValue v) {
    if (v >= 0 && v == g_rax_holder) return REG_RAX;
    if (!ra || v < 0 || v >= ra->num_values) return -1;
    int r = ra->reg[v];
    return (r >= 0 && r < 16) ? r : -1;
}


/* Chase label through a block of identity COPYs ending in BR.
 * After RA, phi-resolution COPYs on a continue/skip arm often coalesce to
 * the same home; the arm is then only `jmp join`.  Retarget branches to the
 * join and mark the empty arm skipped so we emit `jcc join` instead of
 * `jcc arm; arm: jmp join`. */
static int chase_identity_br_label(const IRFunction *fn, const RAResult *ra,
                                   char *fused_skip, int *label_alias,
                                   int nlabels, int lab, int depth) {
    if (!fn || lab < 0 || depth > 8) return lab;
    if (label_alias && lab < nlabels && label_alias[lab] >= 0)
        return chase_identity_br_label(fn, ra, fused_skip, label_alias, nlabels,
                                       label_alias[lab], depth + 1);
    size_t at = (size_t)-1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL && (int)in->imm == lab) {
            at = i;
            break;
        }
    }
    if (at == (size_t)-1) return lab;
    size_t i = at + 1;
    while (i < fn->insts.len) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_DBG_VALUE) { i++; continue; }
        if (fused_skip && fused_skip[i]) { i++; continue; }
        if (in->op == IR_COPY) {
            int dh = gp_home(ra, in->dst);
            int sh = gp_home(ra, in->a);
            if (dh >= 0 && sh >= 0 && dh == sh) { i++; continue; }
            if (ra && in->dst >= 0 && in->a >= 0
                && in->dst < ra->num_values && in->a < ra->num_values
                && ra->reg[in->dst] < 0 && ra->reg[in->a] < 0
                && ra->spill_slot[in->dst] >= 0
                && ra->spill_slot[in->dst] == ra->spill_slot[in->a]) {
                i++; continue;
            }
            return lab;
        }
        if (in->op == IR_BR) {
            int dest = (int)in->imm;
            if (dest < 0 || dest == lab) return lab;
            /* Retarget only — leave the empty arm's jmp in place so emit
             * order and label_off stay stable (fixed-point friendly). */
            if (label_alias && lab >= 0 && lab < nlabels)
                label_alias[lab] = dest;
            return chase_identity_br_label(fn, ra, fused_skip, label_alias,
                                          nlabels, dest, depth + 1);
        }
        return lab;
    }
    return lab;
}


/* Prefer a live trunc_fwd alias for a sole-use narrow TRUNC: the store
 * can encode the source's low byte directly (r11b / r12b / …). */
static int store_val_reg(const RAResult *ra, IRValue v) {
    if (v == trunc_fwd_v && trunc_fwd_reg >= 0 && trunc_fwd_reg != REG_RSP)
        return trunc_fwd_reg;
    return gp_home(ra, v);
}

/* True if some SSA value's allocated GP home is register `r`. */
static int gp_reg_is_home(const RAResult *ra, int r) {
    if (!ra || r < 0) return 0;
    for (int v = 0; v < ra->num_values; v++)
        if (ra->reg[v] == r) return 1;
    return 0;
}

/* Caller-saved scratch other than a, b, c, and RSP.  Prefer a register
 * that is not any SSA value's home so isel does not clobber a loop-carried
 * value that merely is not an operand of the current instruction. */
static int pick_gp_scratch(const RAResult *ra, int a, int b, int c) {
    static const int cands[] = {
        REG_RAX, REG_RCX, REG_RDX, REG_RSI, REG_RDI,
        REG_R8, REG_R9, REG_R10, REG_R11
    };
    int fallback = -1;
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        int r = cands[i];
        if (r == a || r == b || r == c || r == REG_RSP) continue;
        if (!gp_reg_is_home(ra, r)) return r;
        if (fallback < 0) fallback = r;
    }
    return fallback >= 0 ? fallback : REG_RAX;
}

static void emit_movq_xmm_mem_disp(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0xF3);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0x7E);
    emit_modrm_disp(b, dst, base, off);
}
static void emit_movq_mem_xmm_disp(Buffer *b, int base, int src, int off) {
    frame_base_off(&base, &off);
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, src, base);
    emit_byte(b, 0x0F);
    emit_byte(b, 0xD6);
    emit_modrm_disp(b, src, base, off);
}

static void emit_vec_load_xmm_disp(Buffer *b, int xmm, int base, int off, int vec_sz) {
    if (vec_sz >= 16) emit_movups_load_disp(b, xmm, base, off);
    else if (vec_sz >= 8) emit_movq_xmm_mem_disp(b, xmm, base, off);
    else {
        frame_base_off(&base, &off);
        emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, xmm, base);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x6E);
        emit_modrm_disp(b, xmm, base, off);
    }
}
static void emit_vec_store_xmm_disp(Buffer *b, int base, int xmm, int off, int vec_sz) {
    if (vec_sz >= 16) emit_movups_store_disp(b, base, xmm, off);
    else if (vec_sz >= 8) emit_movq_mem_xmm_disp(b, base, xmm, off);
    else {
        frame_base_off(&base, &off);
        emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, xmm, base);
        emit_byte(b, 0x0F);
        emit_byte(b, 0x7E);
        emit_modrm_disp(b, xmm, base, off);
    }
}

/* Pointer home of `v`, or a scratch if it is spilled.  The SSA home is
 * not modified: callers apply a displacement in the memory operand. */
static int vnarrow_base(Buffer *b, IRValue v, const RAResult *ra,
                        int prefer, int reserved) {
    int h = gp_home(ra, v);
    if (h >= 0 && h != REG_RSP)
        return h;
    int dst = prefer;
    if (dst == reserved || dst == REG_RSP) {
        if (reserved != REG_RAX) dst = REG_RAX;
        else if (reserved != REG_RCX) dst = REG_RCX;
        else dst = REG_RDX;
    }
    ensure_reg(b, v, dst, ra);
    return dst;
}

static void vnarrow_broadcast_round(Buffer *b, const RAResult *ra, IRValue round,
                                    int reserved, int xmm) {
    int rr = (reserved == REG_RDX) ? REG_RAX : REG_RDX;
    ensure_reg(b, round, rr, ra);
    emit_movd_xmm_gp(b, xmm, rr);
    emit_sse_pshuflw0(b, xmm);
    emit_sse_pshufd0(b, xmm);
}

/* Register-only 8-wide narrow kernel.  `R` holds a pre-broadcast word
 * splat of the invariant round, or -1 to materialize it here. */
static void emit_vnarrow_regs(Buffer *b, const RAResult *ra,
                              IRValue sb, IRValue ss, IRValue ub, IRValue uw,
                              IRValue dstb, IRValue dsts, IRValue round,
                              int bdisp, int sdisp, int reserved,
                              int T, int U, int R) {
    const int A = XMM_SCRATCH0, C = XMM_SCRATCH1;
    int p = vnarrow_base(b, sb, ra, REG_RAX, reserved);
    emit_vec_load_xmm_disp(b, A, p, bdisp, 8);
    emit_sse_int_rr(b, 0xEF, C, C);
    emit_sse_int_rr(b, 0x64, C, A);
    emit_sse_int_rr(b, 0x60, A, C);
    p = vnarrow_base(b, ss, ra, REG_RCX, reserved);
    emit_vec_load_xmm_disp(b, C, p, sdisp, 16);
    emit_sse_int_rr(b, 0xFD, A, C);
    emit_sse_mov_rr(b, T, A);

    p = vnarrow_base(b, ub, ra, REG_RAX, reserved);
    emit_vec_load_xmm_disp(b, C, p, bdisp, 8);
    emit_sse_int_rr(b, 0xEF, A, A);
    emit_sse_int_rr(b, 0x60, C, A);
    p = vnarrow_base(b, uw, ra, REG_RCX, reserved);
    emit_vec_load_xmm_disp(b, A, p, sdisp, 16);
    emit_sse_int_rr(b, 0xFD, C, A);
    emit_sse_mov_rr(b, U, C);

    emit_sse_mov_rr(b, A, T);
    if (R >= 0)
        emit_sse_mov_rr(b, C, R);
    else
        vnarrow_broadcast_round(b, ra, round, reserved, C);
    emit_sse_int_rr(b, 0xFD, A, C);
    emit_sse_mov_rr(b, C, U);
    emit_sse_int_rr(b, 0xFD, C, A);
    emit_sse_int_rr(b, 0x75, A, A);
    emit_sse_psrlw8(b, A);
    emit_sse_int_rr(b, 0xDB, C, A);
    emit_sse_int_rr(b, 0x67, C, C);
    p = vnarrow_base(b, dstb, ra, REG_RAX, reserved);
    emit_vec_store_xmm_disp(b, p, C, bdisp, 8);

    emit_sse_mov_rr(b, A, T);
    p = vnarrow_base(b, uw, ra, REG_RCX, reserved);
    emit_vec_load_xmm_disp(b, C, p, sdisp, 16);
    emit_sse_int_rr(b, 0xEF, A, C);
    p = vnarrow_base(b, dsts, ra, REG_RAX, reserved);
    emit_vec_store_xmm_disp(b, p, A, sdisp, 16);
}

/* True 16-wide kernel: one 16-byte byte load unpacked with punpcklbw
 * and punpckhbw, plus two 16-byte short loads.  `R` is a word splat of
 * the invariant round.  T[0..8] are distinct unused XMM registers. */
static void emit_vnarrow16_regs(Buffer *b, const RAResult *ra,
                                IRValue sb, IRValue ss, IRValue ub, IRValue uw,
                                IRValue dstb, IRValue dsts,
                                int reserved, int R, const int *T) {
    int sb_r = vnarrow_base(b, sb, ra, REG_RAX, reserved);
    int ss_r = vnarrow_base(b, ss, ra, REG_RCX, reserved);
    int ub_r = vnarrow_base(b, ub, ra, REG_RAX, reserved);
    int uw_r = vnarrow_base(b, uw, ra, REG_RCX, reserved);
    int db_r = vnarrow_base(b, dstb, ra, REG_RAX, reserved);
    int ds_r = vnarrow_base(b, dsts, ra, REG_RCX, reserved);

    int sbyte = T[0];
    int sign  = T[1];
    int tlo   = T[2];
    int thi   = T[3];
    int ulo   = T[4];
    int uhi   = T[5];
    int wlo   = T[6];
    int whi   = T[7];
    int mask  = T[8];

    /* t = sext(sbytes) + swords, split into low/high 8 words. */
    emit_vec_load_xmm_disp(b, sbyte, sb_r, 0, 16);
    emit_sse_int_rr(b, 0xEF, sign, sign);          /* pxor sign,sign */
    emit_sse_int_rr(b, 0x64, sign, sbyte);         /* pcmpgtb 0, sbytes */
    emit_sse_mov_rr(b, tlo, sbyte);
    emit_sse_int_rr(b, 0x60, tlo, sign);           /* punpcklbw */
    emit_sse_int_rr(b, 0x68, sbyte, sign);         /* punpckhbw */
    emit_sse_mov_rr(b, thi, sbyte);
    emit_vec_load_xmm_disp(b, sign, ss_r, 0, 16);
    emit_sse_int_rr(b, 0xFD, tlo, sign);           /* paddw tlo, swords_lo */
    emit_vec_load_xmm_disp(b, sign, ss_r, 16, 16);
    emit_sse_int_rr(b, 0xFD, thi, sign);           /* paddw thi, swords_hi */

    /* u = zext(bytes) + words. */
    emit_vec_load_xmm_disp(b, sbyte, ub_r, 0, 16);
    emit_sse_int_rr(b, 0xEF, sign, sign);
    emit_sse_mov_rr(b, ulo, sbyte);
    emit_sse_int_rr(b, 0x60, ulo, sign);           /* punpcklbw / zero */
    emit_sse_int_rr(b, 0x68, sbyte, sign);         /* punpckhbw / zero */
    emit_sse_mov_rr(b, uhi, sbyte);
    emit_vec_load_xmm_disp(b, wlo, uw_r, 0, 16);
    emit_sse_int_rr(b, 0xFD, ulo, wlo);
    emit_vec_load_xmm_disp(b, whi, uw_r, 16, 16);
    emit_sse_int_rr(b, 0xFD, uhi, whi);

    /* bytes = (u + t + round) truncated to 8 bits. */
    emit_sse_int_rr(b, 0xFD, ulo, tlo);
    emit_sse_int_rr(b, 0xFD, ulo, R);
    emit_sse_int_rr(b, 0xFD, uhi, thi);
    emit_sse_int_rr(b, 0xFD, uhi, R);
    emit_sse_int_rr(b, 0x75, mask, mask);          /* pcmpeqw */
    emit_sse_psrlw8(b, mask);
    emit_sse_int_rr(b, 0xDB, ulo, mask);
    emit_sse_int_rr(b, 0xDB, uhi, mask);
    emit_sse_int_rr(b, 0x67, ulo, uhi);            /* packuswb */
    emit_vec_store_xmm_disp(b, db_r, ulo, 0, 16);

    /* swords = t xor words */
    emit_sse_int_rr(b, 0xEF, tlo, wlo);
    emit_sse_int_rr(b, 0xEF, thi, whi);
    emit_vec_store_xmm_disp(b, ds_r, tlo, 0, 16);
    emit_vec_store_xmm_disp(b, ds_r, thi, 16, 16);
}

static int remat_sib_index(Buffer *b, const IRFunction *fn, const int *def,
                          const RAResult *ra, const int *alloca_off,
                          IRValue v, int dst, int depth);

/* Set for one function's isel: spilled rematable SIB-index trees that
 * were fused_skip'd are rebuilt here instead of being reloaded from a
 * spill slot.  Named O0 locals stay in memory. */
static const IRFunction *sib_remat_fn;
static const int *sib_remat_def;
static const int *sib_remat_alloca;
static const char *sib_remat_skip;

/* SIB/abs32 index: prefer the value's GP home (gcc -O0 style) so we do not
 * copy into %rcx on every memop.  RSP cannot be an index register.
 * A spilled SSA temp used only as a SIB index (zext(i&3) for a[i&3]) is
 * rematerialized from its pinned frame load when the defining tree was
 * skipped; do not reload a stale spill. */
static int ensure_index(Buffer *b, IRValue v, const RAResult *ra) {
    int home = gp_home(ra, v);
    if (home >= 0 && home != REG_RSP)
        return home;
    if (sib_remat_fn && sib_remat_def && sib_remat_alloca && sib_remat_skip
        && v >= 0 && v < sib_remat_fn->next_value_id
        && sib_remat_def[v] >= 0 && sib_remat_skip[sib_remat_def[v]]
        && remat_sib_index(b, sib_remat_fn, sib_remat_def, ra, sib_remat_alloca,
                           v, REG_RCX, 0))
        return REG_RCX;
    ensure_reg(b, v, REG_RCX, ra);
    return REG_RCX;
}

static void emit_modrm_sib_disp(Buffer *b, int reg_field, int base, int index,
                                int scale2, int off);

static void emit_arith_rm_sib(Buffer *b, uint8_t op, int dst, int base,
                              int index, int scale2, int off, int width) {
    frame_base_off(&base, &off);
    emit_rex_if(b, alu_w64(width), dst, index, base);
    emit_byte(b, (uint8_t)(op + 2));
    emit_modrm_sib_disp(b, dst, base, index, scale2, off);
}

/* andb/orb/… %src8, off(%base,%idx,scale).  op is the 32-bit form. */
static void emit_arith_r8_sib(Buffer *b, int op, int base, int index,
                              int scale2, int off, int src) {
    frame_base_off(&base, &off);
    int need_rex = (src >= 4 && src <= 7) || src >= 8 || base >= 8 || index >= 8;
    if (need_rex)
        emit_byte(b, (uint8_t)(0x40 | ((src & 8) >> 1) | ((index & 8) >> 2)
                               | ((base & 8) >> 3)));
    emit_byte(b, (uint8_t)(op & ~1));
    emit_modrm_sib_disp(b, src, base, index, scale2, off);
}

static void emit_arith_r16_sib(Buffer *b, int op, int base, int index,
                               int scale2, int off, int src) {
    frame_base_off(&base, &off);
    emit_byte(b, 0x66);
    emit_rex_if(b, 0, src, index, base);
    emit_byte(b, (uint8_t)op);
    emit_modrm_sib_disp(b, src, base, index, scale2, off);
}

static void emit_arith_r_sib(Buffer *b, uint8_t op, int base, int index,
                             int scale2, int off, int src, int width) {
    if (width == 1) {
        emit_arith_r8_sib(b, (int)op, base, index, scale2, off, src);
        return;
    }
    if (width == 2) {
        emit_arith_r16_sib(b, (int)op, base, index, scale2, off, src);
        return;
    }
    frame_base_off(&base, &off);
    emit_rex_if(b, alu_w64(width), src, index, base);
    emit_byte(b, op);
    emit_modrm_sib_disp(b, src, base, index, scale2, off);
}

/* andb/orb/… $imm8, off(%base,%idx,scale). */
static void emit_arith_imm8_sib(Buffer *b, int ext, int base, int index,
                                int scale2, int off, int32_t imm) {
    frame_base_off(&base, &off);
    if (base >= 8 || index >= 8)
        emit_byte(b, (uint8_t)(0x40 | ((index & 8) >> 2) | ((base & 8) >> 3)));
    emit_byte(b, 0x80);
    emit_modrm_sib_disp(b, ext, base, index, scale2, off);
    emit_byte(b, (uint8_t)imm);
}

static void emit_arith_imm16_sib(Buffer *b, int ext, int base, int index,
                                 int scale2, int off, int32_t imm) {
    frame_base_off(&base, &off);
    int imm8 = (imm >= -128 && imm <= 127);
    emit_byte(b, 0x66);
    if (base >= 8 || index >= 8)
        emit_byte(b, (uint8_t)(0x40 | ((index & 8) >> 2) | ((base & 8) >> 3)));
    emit_byte(b, imm8 ? 0x83 : 0x81);
    emit_modrm_sib_disp(b, ext, base, index, scale2, off);
    if (imm8)
        emit_byte(b, (uint8_t)imm);
    else {
        emit_byte(b, (uint8_t)imm);
        emit_byte(b, (uint8_t)(imm >> 8));
    }
}

static void emit_arith_imm32_sib(Buffer *b, int ext, int base, int index,
                                 int scale2, int off, int32_t imm) {
    frame_base_off(&base, &off);
    int imm8 = (imm >= -128 && imm <= 127);
    if (base >= 8 || index >= 8)
        emit_byte(b, (uint8_t)(0x40 | ((index & 8) >> 2) | ((base & 8) >> 3)));
    emit_byte(b, imm8 ? 0x83 : 0x81);
    emit_modrm_sib_disp(b, ext, base, index, scale2, off);
    if (imm8)
        emit_byte(b, (uint8_t)imm);
    else
        emit_int32(b, imm);
}

static void emit_arith_imm_sib_w(Buffer *b, int ext, int base, int index,
                                int scale2, int off, int32_t imm, int width) {
    if (width == 1)
        emit_arith_imm8_sib(b, ext, base, index, scale2, off, imm);
    else if (width == 2)
        emit_arith_imm16_sib(b, ext, base, index, scale2, off, imm);
    else
        emit_arith_imm32_sib(b, ext, base, index, scale2, off, imm);
}

/* Indirect *p / *p=: use p's GP home when live (chacha quarter).  Spilled
 * pointers still stage through %rcx.  Refuse %rsp/%rbp (mod=0 rm=4/5 are
 * SIB / disp32).  When allow_high is 0 (x87 fldt/fstpt), also refuse r8-r15. */
static int ensure_ptr(Buffer *b, IRValue v, const RAResult *ra, int allow_high) {
    int home = gp_home(ra, v);
    if (home >= 0 && (allow_high || home < 8) && home != REG_RSP && home != REG_RBP)
        return home;
    ensure_reg(b, v, REG_RCX, ra);
    return REG_RCX;
}

/* Prefer dest home so we don't copy rax→dr.  Avoid rcx (holds b) and b's home. */
static int pick_alu_acc(int dr, int avoid) {
    if (dr >= 0 && dr != REG_RCX && dr != avoid)
        return dr;
    if (avoid == REG_RAX) return REG_RDX;
    return REG_RAX;
}

static void finish_gp_dst(Buffer *b, int acc, int dr, int dst, const RAResult *ra,
                          int width, int is_unsigned) {
    mask_after_alu(b, acc, width, is_unsigned);
    if (dr >= 0 && dr != acc) emit_mov_rr(b, dr, acc);
    spill_if_needed(b, dst, dr >= 0 ? dr : acc, ra);
}

static int ssa_const_imm(const IRFunction *fn, const int *def, IRValue v, int64_t *imm);
static int ssa_const_imm_chain(const IRFunction *fn, const int *def, IRValue v, int64_t *imm);
static int imm_fits_i32(int64_t imm);
static int imm_fits_bitwise_u32(int64_t imm);
static int remat_add_imm(Buffer *b, const IRFunction *fn, const int *def,
                         const RAResult *ra, const int *alloca_off,
                         IRValue v, int dst);
static int materialize_stack_arg_gp(Buffer *b, const IRFunction *fn,
                                    const int *def, const RAResult *ra,
                                    const int *alloca_off, IRValue v);

/* gcc -O0: *2/4/8 → shl; *3/5/9 → lea [acc+acc*2/4/8].  Larger
 * constants (e.g. array stride *160) stay as imul — one imul beats a
 * longer lea/shl chain there. */
static int emit_mul_imm_strength_rr(Buffer *b, int dst, int src, int64_t imm, int width) {
    if (dst == src) {
        int sh;
        if (imm == 2) sh = 1;
        else if (imm == 4) sh = 2;
        else if (imm == 8) sh = 3;
        else if (imm == 3 || imm == 5 || imm == 9) {
            int sc = (imm == 3) ? 1 : (imm == 5) ? 2 : 3;
            if (src == REG_RSP) return 0;
            emit_rex_if(b, alu_w64(width), dst, src, src);
            emit_byte(b, 0x8D);
            emit_modrm_sib_disp(b, dst, src, src, sc, 0);
            return 1;
        } else
            return 0;
        emit_shift_imm_w(b, 4, dst, sh, width);
        return 1;
    }
    if (src == REG_RSP) return 0;
    if (imm == 2 || imm == 3 || imm == 5 || imm == 9) {
        int sc = (imm == 2) ? 0 : (imm == 3) ? 1 : (imm == 5) ? 2 : 3;
        emit_rex_if(b, alu_w64(width), dst, src, src);
        emit_byte(b, 0x8D);
        emit_modrm_sib_disp(b, dst, src, src, sc, 0);
        return 1;
    }
    if (imm == 4 || imm == 8) {
        /* lea 0x0(,%src,4|8), %dst — avoids 3-cycle imul port contention. */
        int sc = (imm == 4) ? 2 : 3;
        emit_rex_if(b, alu_w64(width), dst, src, 0);
        emit_byte(b, 0x8D);
        emit_modrm(b, 0, dst, 4);
        emit_byte(b, (uint8_t)((sc << 6) | ((src & 7) << 3) | 5));
        emit_int32(b, 0);
        return 1;
    }
    return 0;
}

static int emit_mul_imm_strength(Buffer *b, int acc, int64_t imm, int width) {
    return emit_mul_imm_strength_rr(b, acc, acc, imm, width);
}


static int value_unique_def(const IRFunction *fn, IRValue v);
static int fold_ptr_off(const IRFunction *fn, const int *def, const int *alloca_off,
                        IRValue v, int *out_off, int depth);

/* Sole-use frame LOAD into dst — pairs with fused_skip of that LOAD so
 * is_prime `i>>3` / `i&7` load straight into the ALU acc (no home bounce). */
static int remat_sole_frame_load(Buffer *b, const IRFunction *fn, const int *def,
                                 const int *alloca_off, IRValue v, int dst) {
    if (!fn || !def || !alloca_off) return 0;
    /* O0 often inserts a same-width TRUNC/COPY in front of the load
     * (`op & 15`).  Peel those so the ALU remats from the frame. */
    int peel_w = 0, peel_u = 1;
    for (int depth = 0; depth < 6; depth++) {
        if (v < 0 || v >= fn->next_value_id || def[v] < 0
            || !value_unique_def(fn, v))
            return 0;
        const IRInst *d = &fn->insts.data[def[v]];
        if (d->op == IR_COPY && d->a >= 0) {
            v = d->a;
            continue;
        }
        if (d->op == IR_TRUNC && !d->is_float && d->a >= 0) {
            if (d->width > 0) peel_w = d->width;
            peel_u = d->is_unsigned;
            v = d->a;
            continue;
        }
        if (d->op != IR_LOAD && d->op != IR_LOAD_PTR) return 0;
        int off = 0;
        if (!fold_ptr_off(fn, def, alloca_off, d->a, &off, 0) || off == 0)
            return 0;
        int w = peel_w > 0 ? peel_w : (d->width > 0 ? d->width : 4);
        emit_load_disp(b, dst, REG_RBP, off, w, peel_w > 0 ? peel_u : d->is_unsigned);
        return 1;
    }
    return 0;
}

/* Binary integer ALU at native width, with gcc-O0-style immediates.
 * When `need_flags` is set (e.g. 128-bit add/sub carry chain), never lower
 * ADD to `lea`, which does not set CF/OF. */
/* Unique def is __fakecc_cas_bool (sete 0/1); peel COPY/ZEXT/TRUNC/SEXT. */
static int ssa_is_cas_bool01(const IRFunction *fn, const int *def, IRValue v) {
    if (!fn || !def || v < 0 || v >= fn->next_value_id || def[v] < 0)
        return 0;
    if (!value_unique_def(fn, v)) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    for (int hop = 0; hop < 6; hop++) {
        if ((d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
             || d->op == IR_TRUNC)
            && d->a >= 0 && d->a < fn->next_value_id && def[d->a] >= 0
            && value_unique_def(fn, d->a)) {
            d = &fn->insts.data[def[d->a]];
            continue;
        }
        break;
    }
    return d->op == IR_CALL && d->call_name
        && strcmp(d->call_name, "__fakecc_cas_bool") == 0;
}

static void isel_arith(Buffer *b, const IRInst *inst, const IRFunction *fn,
                       const int *def, const RAResult *ra, const int *alloca_off,
                       int dr, int is_mul, int need_flags) {
    int width = inst->width > 0 ? inst->width : 8;
    int64_t imm_a = 0, imm_b = 0;
    int bitwise = !is_mul && (inst->op == IR_BAND || inst->op == IR_BOR
                              || inst->op == IR_BXOR);
    /* Peel TRUNC/COPY of a literal only for bitwise (and $15 / or $1).
     * Using the chain for ADD made O1 align fold `_Alignof` sums as
     * add-imm from a recycled GP home. */
    int fb = (bitwise ? ssa_const_imm_chain(fn, def, inst->b, &imm_b)
                      : ssa_const_imm(fn, def, inst->b, &imm_b))
             && (imm_fits_i32(imm_b)
                 || (bitwise && imm_fits_bitwise_u32(imm_b)));
    int fa = !is_mul && inst->op != IR_SUB &&
             (bitwise ? ssa_const_imm_chain(fn, def, inst->a, &imm_a)
                      : ssa_const_imm(fn, def, inst->a, &imm_a))
             && (imm_fits_i32(imm_a)
                 || (bitwise && imm_fits_bitwise_u32(imm_a)));
    if (is_mul)
        fa = ssa_const_imm(fn, def, inst->a, &imm_a) && imm_fits_i32(imm_a);
    int acc;
    uint8_t rr_op = 0x01;
    int imm_ext = 0;
    if (!is_mul) {
        if (inst->op == IR_SUB) { rr_op = 0x29; imm_ext = 5; }
        else if (inst->op == IR_BAND) { rr_op = 0x21; imm_ext = 4; }
        else if (inst->op == IR_BOR) { rr_op = 0x09; imm_ext = 1; }
        else if (inst->op == IR_BXOR) { rr_op = 0x31; imm_ext = 6; }
    }
    /* BXOR with a sete/cas_bool 0/1: xor only the low byte into the other
     * operand's home (gcc sete then later movzbl; here the bool's high bits
     * may be stale when cas_bool skipped the clear xor). */
    if (g_codegen_o1_mode && !is_mul && !need_flags && inst->op == IR_BXOR
        && !inst->is_float) {
        int bool_is_b = 0;
        IRValue bv = -1, ov = -1;
        if (ssa_is_cas_bool01(fn, def, inst->b)) {
            bool_is_b = 1; bv = inst->b; ov = inst->a;
        } else if (ssa_is_cas_bool01(fn, def, inst->a)) {
            bv = inst->a; ov = inst->b;
        }
        if (bv >= 0 && ov >= 0) {
            int bh = gp_home(ra, bv);
            int oh = gp_home(ra, ov);
            int dst = dr >= 0 ? dr : oh;
            if (bh >= 0 && bh != REG_RSP && oh >= 0 && oh != REG_RSP
                && dst == oh && bh != oh) {
                emit_xor8_rr(b, oh, bh);
                spill_if_needed(b, inst->dst, oh, ra);
                return;
            }
        }
        (void)bool_is_b;
    }
    if (fb) {
        /* BAND x, 0xff/0xffff -> movzbl/movzwl (gcc-style; avoids and+mov).
         * O1+ only: O0 keeps locals in memory and a broad movzbl rewrite
         * has miscompiled tls there. */
        if (g_codegen_o1_mode && !is_mul && !need_flags && inst->op == IR_BAND
            && (imm_b == 0xff || imm_b == 0xffff)
            && (width == 4 || width == 8)) {
            int sh = gp_home(ra, inst->a);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0) {
                emit_movzbl_rr(b, dst, sh, imm_b == 0xff ? 1 : 2);
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        /* ADD/SUB r, imm -> lea dst, +/-imm(src) when homes differ. */
        if (!is_mul && !need_flags && inst->op == IR_ADD && imm_fits_i32(imm_b)) {
            int sh = gp_home(ra, inst->a);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0 && sh != dst
                && emit_lea_reg_disp(b, dst, sh, (int32_t)imm_b, width)) {
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        if (!is_mul && !need_flags && inst->op == IR_SUB && imm_fits_i32(-imm_b)) {
            int sh = gp_home(ra, inst->a);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0 && sh != dst
                && emit_lea_reg_disp(b, dst, sh, (int32_t)(-imm_b), width)) {
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        if (is_mul && !need_flags && (width == 4 || width == 8)) {
            int sh = gp_home(ra, inst->a);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0 && sh != dst && sh != REG_RSP) {
                if (!emit_mul_imm_strength_rr(b, dst, sh, imm_b, width))
                    emit_imul_rri_w(b, dst, sh, (int32_t)imm_b, width);
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        acc = pick_alu_acc(dr, -1);
        if (bitwise
            && remat_sole_frame_load(b, fn, def, alloca_off, inst->a, acc))
            ;
        else
            ensure_reg(b, inst->a, acc, ra);
        if (is_mul && !emit_mul_imm_strength(b, acc, imm_b, width))
            emit_imul_imm_w(b, acc, (int32_t)imm_b, width);
        else if (!is_mul) {
            /* u32 masks with the high bit set: 32-bit and/or/xor so the
             * imm32 encoding matches the constant (REX.W would sign-extend
             * 0xffffffe0 into 0xffffffffffffffe0). */
            int ew = width;
            int32_t enc = (int32_t)imm_b;
            if (bitwise && !imm_fits_i32(imm_b) && imm_fits_bitwise_u32(imm_b)) {
                ew = 4;
                enc = (int32_t)(uint32_t)imm_b;
            }
            emit_arith_imm_w(b, imm_ext, acc, enc, ew);
        }
    } else if (fa) {
        if (g_codegen_o1_mode && !is_mul && !need_flags && inst->op == IR_BAND
            && (imm_a == 0xff || imm_a == 0xffff)
            && (width == 4 || width == 8)) {
            int sh = gp_home(ra, inst->b);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0) {
                emit_movzbl_rr(b, dst, sh, imm_a == 0xff ? 1 : 2);
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        if (!is_mul && !need_flags && inst->op == IR_ADD && imm_fits_i32(imm_a)) {
            int sh = gp_home(ra, inst->b);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0 && sh != dst
                && emit_lea_reg_disp(b, dst, sh, (int32_t)imm_a, width)) {
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        if (is_mul && !need_flags && (width == 4 || width == 8)) {
            int sh = gp_home(ra, inst->b);
            int dst = dr >= 0 ? dr : REG_RAX;
            if (sh >= 0 && sh != dst && sh != REG_RSP) {
                if (!emit_mul_imm_strength_rr(b, dst, sh, imm_a, width))
                    emit_imul_rri_w(b, dst, sh, (int32_t)imm_a, width);
                spill_if_needed(b, inst->dst, dst, ra);
                return;
            }
        }
        acc = pick_alu_acc(dr, -1);
        if (bitwise
            && remat_sole_frame_load(b, fn, def, alloca_off, inst->b, acc))
            ;
        else
            ensure_reg(b, inst->b, acc, ra);
        if (is_mul && !emit_mul_imm_strength(b, acc, imm_a, width))
            emit_imul_imm_w(b, acc, (int32_t)imm_a, width);
        else if (!is_mul) {
            int ew = width;
            int32_t enc = (int32_t)imm_a;
            if (bitwise && !imm_fits_i32(imm_a) && imm_fits_bitwise_u32(imm_a)) {
                ew = 4;
                enc = (int32_t)(uint32_t)imm_a;
            }
            emit_arith_imm_w(b, imm_ext, acc, enc, ew);
        }
    } else {
        IRValue op_a = inst->a, op_b = inst->b;
        int ahome = gp_home(ra, op_a);
        int bhome = gp_home(ra, op_b);
        /* Prefer the still-live incoming ABI register for a GP param whose
         * prologue home-copy was skipped (sink9: xor %edx/%ecx directly). */
        if (bitwise && g_codegen_o1_mode) {
            int aa = param_arrival_reg(op_a);
            int ba = param_arrival_reg(op_b);
            if (aa >= 0) ahome = aa;
            if (ba >= 0) bhome = ba;
        }
        /* Three-reg ADD → lea (a,b) when dst differs from both homes.
         * In-place `add` (dr == ahome) still covers gcc cfg acc+i.
         * Width 4 uses address-size override in emit_lea_reg_reg. */
        if (!is_mul && !need_flags && inst->op == IR_ADD && dr >= 0 && ahome >= 0 && bhome >= 0
            && dr != ahome && dr != bhome
            && (width == 4 || width == 8)
            && emit_lea_reg_reg(b, dr, ahome, bhome, width)) {
            return;
        }
        /* Commutative binops (all except SUB): if dr == bhome && dr != ahome,
         * swap operands so the op executes in-place in dr instead of bouncing
         * through RAX (`mov a, rax; add dr, rax; mov rax, dr`). */
        if ((is_mul || inst->op != IR_SUB) && dr >= 0 && dr == bhome && dr != ahome) {
            IRValue tv = op_a; op_a = op_b; op_b = tv;
            int th = ahome; ahome = bhome; bhome = th;
        }
        /* Stack-incoming PARAM (remat=3): xor/and/or directly from the
         * ABI slot (gcc sink9: `xor N(%rsp), %reg`) instead of load+xor. */
        if (bitwise && g_codegen_o1_mode && ra && ra->remat && !is_mul) {
            int mem_off = -1;
            IRValue reg_op = -1;
            if (op_b >= 0 && op_b < ra->num_values && ra->remat[op_b] == 3) {
                mem_off = (int)ra->remat_imm[op_b];
                reg_op = op_a;
            } else if (inst->op != IR_SUB
                       && op_a >= 0 && op_a < ra->num_values
                       && ra->remat[op_a] == 3) {
                mem_off = (int)ra->remat_imm[op_a];
                reg_op = op_b;
            }
            if (mem_off > 0 && reg_op >= 0) {
                int mw = width;
                if (mw != 1 && mw != 2 && mw != 4 && mw != 8) mw = 4;
                /* Prefer 32-bit RMW on GP stack slots (gcc dword xor). */
                if (mw == 8) mw = 4;
                acc = pick_alu_acc(dr, -1);
                ensure_reg(b, reg_op, acc, ra);
                emit_arith_rm_disp(b, rr_op, acc, REG_RBP, mem_off, mw);
                finish_gp_dst(b, acc, dr, inst->dst, ra, width,
                              inst->is_unsigned);
                return;
            }
        }
        acc = pick_alu_acc(dr, bhome);
        if (bitwise
            && remat_sole_frame_load(b, fn, def, alloca_off, op_a, acc))
            ;
        else
            ensure_reg(b, op_a, acc, ra);
        int br = bhome >= 0 ? bhome : REG_RCX;
        if (bhome < 0) ensure_reg(b, op_b, br, ra);
        if (is_mul) emit_imul_rr_w(b, acc, br, width);
        else emit_arith_rr_w(b, rr_op, acc, br, width);
    }
    finish_gp_dst(b, acc, dr, inst->dst, ra, width, inst->is_unsigned);
}

/* IR_ADDO/SUBO/MULO: wrapped result in dst, overflow flag in c.
 * Match gcc -O0: add/sub/imul then setc/seto (CF unsigned / OF signed).
 * Operands are materialised first; only then is the flag reg zeroed so a
 * later setcc yields a clean 0/1 without a movzx. */
/* keep_flags: leave CF/OF live for a fused CBR (no setcc).  Mov/spill of
 * the wrapped result does not clobber flags, so the branch can jnc/jno.
 * wrap_off!=0: sole use is a frame STORE — emit from ALU acc (flag-safe
 * movl) and skip the GP-home shuttle gcc also avoids. */
static void isel_ovf(Buffer *b, const IRInst *inst, const IRFunction *fn,
                     const int *def, const RAResult *ra, const int *alloca_off,
                     int dr, int keep_flags, int wrap_off, int wrap_w) {
    int width = inst->width > 0 ? inst->width : 8;
    int tu = inst->is_unsigned;
    int ov_dr = gp_home(ra, inst->c);
    int64_t imm_b = 0;
    int fb = !(inst->op == IR_MULO && tu)
             && ssa_const_imm(fn, def, inst->b, &imm_b) && imm_fits_i32(imm_b);
    int bhome = fb ? -1 : gp_home(ra, inst->b);
    int ov = -1, acc, br = -1;
    uint8_t cc;

    if (inst->op == IR_MULO && tu) {
        br = bhome >= 0 ? bhome : REG_RCX;
        ensure_reg(b, inst->b, br, ra);
        if (br == REG_RAX) {
            emit_mov_rr(b, REG_RCX, br);
            br = REG_RCX;
        }
        if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, REG_RAX))
            ensure_reg(b, inst->a, REG_RAX, ra);
        if (br == REG_RAX) {
            ensure_reg(b, inst->b, REG_RCX, ra);
            br = REG_RCX;
        }
        if (!keep_flags) {
            ov = (ov_dr >= 0 && ov_dr != REG_RAX && ov_dr != REG_RDX && ov_dr != br)
                 ? ov_dr
                 : ((br != REG_RCX) ? REG_RCX : REG_R11);
            emit_xor_rr(b, ov);
        }
        emit_rex_if(b, alu_w64(width), 0, 0, br);
        emit_byte(b, 0xF7);
        emit_modrm(b, 3, 4, br & 7);
        if (keep_flags && wrap_off != 0)
            emit_store_disp(b, REG_RBP, REG_RAX, wrap_off, wrap_w > 0 ? wrap_w : width);
        else
            finish_gp_dst(b, REG_RAX, dr, inst->dst, ra, width, 1);
        if (!keep_flags)
            emit_setcc_r(b, 0x92 /* setc */, ov);
    } else {
        if (!fb) {
            br = bhome >= 0 ? bhome : REG_RCX;
            if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->b, br))
                ensure_reg(b, inst->b, br, ra);
        }
        acc = pick_alu_acc(dr, br >= 0 ? br : -1);
        if (acc == br)
            acc = (br != REG_RAX) ? REG_RAX : REG_RCX;
        if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, acc))
            ensure_reg(b, inst->a, acc, ra);

        if (!keep_flags) {
            ov = (ov_dr >= 0 && ov_dr != acc && ov_dr != br && ov_dr != REG_RAX)
                 ? ov_dr : REG_RDX;
            if (ov == acc || ov == br)
                ov = (acc != REG_RCX && br != REG_RCX) ? REG_RCX : REG_R11;
            emit_xor_rr(b, ov);
        }

        if (inst->op == IR_MULO) {
            if (fb) emit_imul_imm_w(b, acc, (int32_t)imm_b, width);
            else emit_imul_rr_w(b, acc, br, width);
            if (keep_flags && wrap_off != 0)
                emit_store_disp(b, REG_RBP, acc, wrap_off, wrap_w > 0 ? wrap_w : width);
            else
                finish_gp_dst(b, acc, dr, inst->dst, ra, width, 0);
            cc = 0x90;
        } else {
            uint8_t rr_op = (inst->op == IR_SUBO) ? 0x29 : 0x01;
            int imm_ext = (inst->op == IR_SUBO) ? 5 : 0;
            if (fb) emit_arith_imm_w(b, imm_ext, acc, (int32_t)imm_b, width);
            else emit_arith_rr_w(b, rr_op, acc, br, width);
            if (keep_flags && wrap_off != 0)
                emit_store_disp(b, REG_RBP, acc, wrap_off, wrap_w > 0 ? wrap_w : width);
            else
                finish_gp_dst(b, acc, dr, inst->dst, ra, width, tu);
            cc = tu ? 0x92 : 0x90;
        }
        if (!keep_flags)
            emit_setcc_r(b, cc, ov);
    }

    if (!keep_flags) {
        if (ov_dr >= 0) {
            if (ov_dr != ov) emit_mov_rr(b, ov_dr, ov);
        } else {
            spill_if_needed(b, inst->c, ov, ra);
        }
    }
}

static void isel_shift(Buffer *b, const IRInst *inst, const IRFunction *fn,
                       const int *def, const RAResult *ra, const int *alloca_off,
                       int dr, int ext) {
    int width = inst->width > 0 ? inst->width : 8;
    int64_t imm = 0;
    int acc;
    if (ssa_const_imm_chain(fn, def, inst->b, &imm) && imm >= 0 && imm < 64) {
        /* gcc -O1 prefers lea over shl $1/$2/$3 for x2/x4/x8 (LEA does not
         * write EFLAGS; only used when the shift is a value, not a flag
         * producer - same as the existing x2 path).  x2 keeps (src,src,1);
         * x4/x8 use no-base lea (,%src,4|8) so a preceding copy into dst is
         * unnecessary when dst != src.  shl $4..$7 stay (lea scale max 8). */
        if (g_codegen_o1_mode && ext == 4 && imm >= 1 && imm <= 3
            && (width == 4 || width == 8)) {
            int src = gp_home(ra, inst->a);
            int dst = dr >= 0 ? dr : pick_alu_acc(-1, -1);
            if (src < 0) {
                src = pick_alu_acc(dst == REG_RAX ? REG_RCX : REG_RAX, -1);
                if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, src))
                    ensure_reg(b, inst->a, src, ra);
            }
            int ok = 0;
            if (imm == 1)
                ok = emit_lea_sib(b, dst, src, src, 0, 0, width);
            else
                ok = emit_lea_sib(b, dst, -1, src, (int)imm, 0, width);
            if (ok) {
                finish_gp_dst(b, dst, dr, inst->dst, ra, width, inst->is_unsigned);
                return;
            }
        }
        acc = pick_alu_acc(dr, -1);
        if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, acc))
            ensure_reg(b, inst->a, acc, ra);
        emit_shift_imm_w(b, ext, acc, (int)imm, width);
    } else {
        int ahome = gp_home(ra, inst->a);
        acc = pick_alu_acc(dr, REG_RCX);
        if (ahome == REG_RCX) {
            if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, acc))
                ensure_reg(b, inst->a, acc, ra);
            ensure_reg(b, inst->b, REG_RCX, ra);
        } else {
            ensure_reg(b, inst->b, REG_RCX, ra);
            if (!remat_sole_frame_load(b, fn, def, alloca_off, inst->a, acc))
                ensure_reg(b, inst->a, acc, ra);
        }
        if (ext == 0)
            emit_rol_rcx(b, acc, width);
        else
            emit_shift_cl_w(b, ext, acc, width);
    }
    finish_gp_dst(b, acc, dr, inst->dst, ra, width, inst->is_unsigned);
}

/* XMM spill area sits further from rbp than the GP spill area, so XMM
 * spill slots don't collide with GP ones.  gp_spill_area is the total
 * byte-size of the GP spill region (ra_gp->stack_size).
 * curr_cs_count accounts for the callee-saved register save area above
 * the spill region (see spill_offset above). */
static int spill_offset_xmm(int slot, int gp_spill_area) {
    return -(gp_spill_area + 8 * curr_cs_count + curr_xmm_spill * (slot + 1));
}

static void emit_xmm_copy(Buffer *b, int dst, int src, int nbytes) {
    if (dst == src) return;
    if (nbytes >= 64) emit_evex_vmovaps_rr(b, dst, src);
    else if (nbytes >= 32) emit_vmovaps_rr(b, dst, src);
    else emit_sse_mov_rr(b, dst, src);
}

static void emit_xmm_load_spill(Buffer *b, int dst, int off, int nbytes) {
    int base = REG_RBP, aoff = off;
    frame_base_off(&base, &aoff);
    if (nbytes >= 64) emit_evex_vmovups_mem(b, dst, base, aoff, 0);
    else if (nbytes >= 32) emit_vmovups_mem(b, dst, base, aoff, 0);
    else emit_sse_load_spill(b, dst, off);
}

static void emit_xmm_store_spill(Buffer *b, int src, int off, int nbytes) {
    int base = REG_RBP, aoff = off;
    frame_base_off(&base, &aoff);
    if (nbytes >= 64) emit_evex_vmovups_mem(b, src, base, aoff, 1);
    else if (nbytes >= 32) emit_vmovups_mem(b, src, base, aoff, 1);
    else emit_sse_store_spill(b, src, off);
}

/* Ensure float value `v` is in `dst_xmm`.  Emits movsd or load as needed. */
static void ensure_reg_xmm(Buffer *b, int v, int dst_xmm, const RAResult *ra_xmm,
                           int gp_spill_area) {
    if (!ra_xmm || v < 0 || v >= ra_xmm->num_values) {
        fprintf(stderr, "fakecc: float value %d has no XMM home\n", v);
        exit(1);
    }
    int vr = ra_xmm->reg[v];
    int nbytes = curr_fn ? value_vec_bytes(curr_fn, v) : 0;
    if (vr == dst_xmm) return;
    if (vr >= 0 && vr < 16) {
        emit_xmm_copy(b, dst_xmm, vr, nbytes);
    } else {
        emit_xmm_load_spill(b, dst_xmm,
                            spill_offset_xmm(ra_xmm->spill_slot[v], gp_spill_area),
                            nbytes);
    }
}

/* Store to float value v's XMM spill slot if spilled (no-op if in register). */
static void spill_if_needed_xmm(Buffer *b, int v, int src_xmm,
                                const RAResult *ra_xmm, int gp_spill_area) {
    if (!ra_xmm || v < 0 || v >= ra_xmm->num_values) return;
    if (ra_xmm->reg[v] >= 0 && ra_xmm->reg[v] < 16) return;
    int nbytes = curr_fn ? value_vec_bytes(curr_fn, v) : 0;
    emit_xmm_store_spill(b, src_xmm,
                         spill_offset_xmm(ra_xmm->spill_slot[v], gp_spill_area),
                         nbytes);
}

/* Materialize a float/double constant into xmm_dst.  The IEEE-754 bit
 * pattern lives in inst->float_imm (an int64).  Load it via RAX:
 *   movabs rax, <bits>; movq xmm, rax
 * Works for both float (bits in low 32) and double (all 64 bits). */
static void emit_float_const(Buffer *b, int xmm_dst, int64_t bits) {
    /* +0.0: pxor xmm, xmm (gcc -O0).  Avoids movabs+movq. */
    if (bits == 0) {
        emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, xmm_dst, xmm_dst);
        emit_byte(b, 0x0F);
        emit_byte(b, 0xEF);
        emit_modrm(b, 3, xmm_dst & 7, xmm_dst & 7);
        return;
    }
    /* movabs rax, imm64  →  REX.W B8+0 */
    emit_rex_w(b);
    emit_byte(b, 0xB8);
    for (int i = 0; i < 8; i++)
        emit_byte(b, (uint8_t)(bits >> (i * 8)));
    /* movq xmm_dst, rax */
    emit_movq_xmm_gp(b, xmm_dst, REG_RAX);
}

/* ================================================================== */
/* Comparison helpers                                                  */
/* ================================================================== */

/* Map an IR comparison opcode to the setcc opcode byte.
 *   signed:   sete/setne/setl/setle/setg/setge  (0x94..)
 *   unsigned: sete/setne/setb/setbe/seta/setae  (0x94/95/92/96/97/93) */
static uint8_t ir_cmp_to_setcc(int ir_op, int is_unsigned) {
    if (!is_unsigned) {
        switch (ir_op) {
        case IR_EQ: return 0x94;
        case IR_NE: return 0x95;
        case IR_LT: return 0x9C;
        case IR_LE: return 0x9E;
        case IR_GT: return 0x9F;
        case IR_GE: return 0x9D;
        default:    return 0x94;
        }
    } else {
        switch (ir_op) {
        case IR_EQ: return 0x94;
        case IR_NE: return 0x95;
        case IR_LT: return 0x92;   /* setb */
        case IR_LE: return 0x96;   /* setbe */
        case IR_GT: return 0x97;   /* seta */
        case IR_GE: return 0x93;   /* setae */
        default:    return 0x94;
        }
    }
}

/* ================================================================== */
/* IR → x86-64 codegen                                                 */
/* ================================================================== */

/* Label patch record — a rel32 to be resolved once we know the label's
 * byte offset inside this function's code. */
typedef struct {
    size_t patch_off;     /* absolute offset of the rel32 field in out->text */
    int label;            /* target label id */
    size_t after_off;     /* offset of the instruction *following* the rel32,
                             used as base for rel32 = target - after */
} Patch;

/* Cross-function call patch: the callee is referenced by name; its code
 * offset only becomes known once all functions have been laid out. */
typedef struct {
    size_t patch_off;
    char  *callee;        /* xstrdup'd */
    size_t after_off;
} CallPatch;

/* Function-address load patch: `lea r, [rip+0]` where the target is a function
 * (e.g. `&add` or a function lvalue).  Resolved against the symbol table. */
typedef struct {
    size_t patch_off;
    char  *fn_name;       /* xstrdup'd function name */
} FnAddrPatch;

/* An IR_DBG_VALUE marker seen at code offset `pc`: from there on, source
 * variable `var` (index into fn->dbg_vars) lives wherever SSA value `value`
 * was allocated.  `value` is -1 once the definition has been optimized away. */
typedef struct {
    int    var;
    int    value;
    int    addr_slot;
    size_t pc;
    int    is_const;
    int64_t const_imm;
} DbgObs;

/* Compute which callee-saved registers this function actually uses.
 * Sets used_bit for each of RBX / R12 / R13 / RSI / RDI / R14 / R15 (0 or 1). */
/* IR_ALLOCA never touches its GP home (frame via alloca_off).  IR_ADDR is
 * kept off CS colors by RA, so counting either forced dead push/pop
 * (init/switch/chacha). */
static void collect_callee_saved(const RAResult *ra, const IRFunction *fn,
                                 int used[7],
                                 const char *skip_body, const char *fused_skip,
                                 const int *param_home_off, int nparams) {
    for (int i = 0; i < 7; i++) used[i] = 0;
    if (!ra) return;
    int is_win = (target_current()->os == TOS_WINDOWS);
    char *skip = NULL;
    if (fn && ra->num_values > 0) {
        skip = xmalloc((size_t)ra->num_values);
        memset(skip, 0, (size_t)ra->num_values);
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *in = &fn->insts.data[j];
            if ((in->op == IR_ALLOCA || in->op == IR_ADDR)
                && in->dst >= 0 && in->dst < ra->num_values)
                skip[in->dst] = 1;
        }
        /* PARAM dests with a pinned frame home are stored from the arrival
         * register in the prologue; the push/pop dance and isel never write
         * the RA home.  Counting those homes forced dead rbx/r12/r13
         * push/pop in O0 leaves (sret sum10).  param_home_off==0 still
         * writes the home and must be counted. */
        if (param_home_off && nparams > 0) {
            for (size_t j = 0; j < fn->insts.len; j++) {
                const IRInst *in = &fn->insts.data[j];
                if (in->op != IR_PARAM) continue;
                int p = (int)in->imm;
                if (p < 0 || p >= nparams) continue;
                if (param_home_off[p] == 0) continue;
                if (in->dst >= 0 && in->dst < ra->num_values)
                    skip[in->dst] = 1;
            }
        }
        /* Homes of fused-away or skipped defs are never written.  Counting
         * them forced dead rbx/r12/r13 push/pop in O0 leaves (sret sum10). */
        if (skip_body || fused_skip) {
            char *emitted = xmalloc((size_t)ra->num_values);
            memset(emitted, 0, (size_t)ra->num_values);
            for (size_t j = 0; j < fn->insts.len; j++) {
                const IRInst *in = &fn->insts.data[j];
                if ((skip_body && skip_body[j])
                    || (fused_skip && fused_skip[j]
                        && in->op != IR_DIV && in->op != IR_MOD
                        && in->op != IR_UMULH && in->op != IR_ADD
                        && in->op != IR_SUB))
                    continue;
                if (in->dst >= 0 && in->dst < ra->num_values)
                    emitted[in->dst] = 1;
                if (ir_op_with_overflow(in->op) && in->c >= 0
                    && in->c < ra->num_values)
                    emitted[in->c] = 1;
            }
            for (int v = 0; v < ra->num_values; v++) {
                if (!emitted[v]) skip[v] = 1;
            }
            free(emitted);
        }
    }
    for (int v = 0; v < ra->num_values; v++) {
        if (skip && skip[v]) continue;
        int r = ra->reg[v];
        if (r == REG_RBX) used[0] = 1;
        else if (r == REG_R12) used[1] = 1;
        else if (r == REG_R13) used[2] = 1;
        else if (is_win && r == REG_RSI) used[3] = 1;
        else if (is_win && r == REG_RDI) used[4] = 1;
        else if (r == REG_R14) used[5] = 1;
        else if (r == REG_R15) used[6] = 1;
    }
    free(skip);
}

/* mov [base+off], %reg  →  REX.W 89 [mod=01/10 reg=src rm=base] disp. */
static void emit_store_base_off(Buffer *b, int base, int reg, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, reg, base);
    emit_byte(b, 0x89);
    emit_modrm_disp(b, reg, base, off);
}

/* mov %reg, [base+off] (load). */
static void emit_load_base_off(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 1, dst, base);
    emit_byte(b, 0x8B);
    emit_modrm_disp(b, dst, base, off);
}

/* mov [base+off], %reg (32-bit). */
static void emit_store_base_off32(Buffer *b, int base, int reg, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, reg, base);
    emit_byte(b, 0x89);
    emit_modrm_disp(b, reg, base, off);
}

/* mov reg, [base+off] (32-bit load) → 8B [mod=01/10 reg=dst rm=base] disp (no REX.W). */
static void emit_load_base_off32(Buffer *b, int dst, int base, int off) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, dst, base);
    emit_byte(b, 0x8B);
    emit_modrm_disp(b, dst, base, off);
}


static void emit_epilogue(Buffer *b, int stack_size, const int cs_used[7], int has_dyn_alloca, int omit_fp);
/* GNU __builtin_apply_args / __builtin_apply block layout for x86-64 SysV,
 * matching gcc/builtins.cc apply_args_size() + ix86_function_arg_regno_p:
 *
 *   +0    incoming stack-arg pointer (rbp+16)
 *   +8    rax  +16 rdx  +24 rcx  +32 rsi  +40 rdi  +48 r8  +56 r9
 *   +64   xmm0..xmm7 as 16-byte slots (TImode / V2DFmode)
 *   total 192
 *
 * Result block (apply_result_size / ix86_function_value_regno_p):
 *   +0 rax  +8 rdx  +16 rsi  +24 rdi  +32 xmm0  +48 xmm1
 *   total 64
 */
#define APPLY_ARGS_SIZE    192
#define APPLY_RESULT_SIZE  64
#define APPLY_ARGS_RAX     8
#define APPLY_ARGS_RDX     16
#define APPLY_ARGS_RCX     24
#define APPLY_ARGS_RSI     32
#define APPLY_ARGS_RDI     40
#define APPLY_ARGS_R8      48
#define APPLY_ARGS_R9      56
#define APPLY_ARGS_XMM     64
#define APPLY_RES_RAX      0
#define APPLY_RES_RDX      8
#define APPLY_RES_RSI      16
#define APPLY_RES_RDI      24
#define APPLY_RES_XMM0     32
#define APPLY_RES_XMM1     48

/* movaps xmm <-> [base+off].  store=1 writes memory.  Address must be
 * 16-byte aligned (GCC uses GET_MODE_ALIGNMENT of the SSE mode). */
static void emit_sse_movaps_base_off(Buffer *b, int xmm, int base, int off, int store) {
    frame_base_off(&base, &off);
    emit_rex_wrb(b, 0, xmm, base);
    emit_byte(b, 0x0F);
    emit_byte(b, store ? 0x29 : 0x28);
    int need_sib = ((base & 7) == 4);
    if (off >= -128 && off <= 127) {
        emit_modrm(b, 1, xmm, need_sib ? 4 : base);
        if (need_sib) emit_byte(b, 0x24);
        emit_byte(b, (uint8_t)(off & 0xFF));
    } else {
        emit_modrm(b, 2, xmm, need_sib ? 4 : base);
        if (need_sib) emit_byte(b, 0x24);
        emit_int32(b, off);
    }
}

static void emit_vec16_move_disp(Buffer *b, int xmm, int base, int off,
                                 int store, int aligned) {
    if (aligned)
        emit_sse_movaps_base_off(b, xmm, base, off, store);
    else if (store)
        emit_movups_store_disp(b, base, xmm, off);
    else
        emit_movups_load_disp(b, xmm, base, off);
}

/* Packed 16-byte op: dst_xmm = dst_xmm OP src, src is either src_xmm
 * (src_is_mem=0) or [base+off] (src_is_mem=1).  Memory form does not
 * require 16-byte alignment (unlike movaps). */
static void emit_vec16_packed_op(Buffer *b, const IRInst *inst, int dst_xmm,
                                 int src_is_mem, int src_xmm_or_base, int off) {
    int elem_sz = (int)inst->imm;
    int is_float = inst->is_float;
    int rm = src_xmm_or_base;
    if (is_float) {
        if (elem_sz >= 8) emit_byte(b, 0x66);
        emit_rex_wrb(b, 0, dst_xmm, rm);
        emit_byte(b, 0x0F);
        if (inst->op == IR_VADD) emit_byte(b, 0x58);
        else if (inst->op == IR_VSUB) emit_byte(b, 0x5C);
        else if (inst->op == IR_VMUL) emit_byte(b, 0x59);
        else if (inst->op == IR_VDIV) emit_byte(b, 0x5E);
        else if (inst->op == IR_VBAND) emit_byte(b, 0x54);
        else if (inst->op == IR_VBOR) emit_byte(b, 0x56);
        else emit_byte(b, 0x57);
        if (src_is_mem) emit_modrm_disp(b, dst_xmm, rm, off);
        else emit_modrm(b, 3, dst_xmm, rm);
        return;
    }
    emit_byte(b, 0x66);
    emit_rex_wrb(b, 0, dst_xmm, rm);
    emit_byte(b, 0x0F);
    if (inst->op == IR_VBAND)
        emit_byte(b, 0xDB);
    else if (inst->op == IR_VBOR)
        emit_byte(b, 0xEB);
    else if (inst->op == IR_VBXOR)
        emit_byte(b, 0xEF);
    else if (elem_sz == 1)
        emit_byte(b, inst->op == IR_VSUB ? 0xF8 : 0xFC);
    else if (elem_sz == 2) {
        if (inst->op == IR_VADD) emit_byte(b, 0xFD);
        else if (inst->op == IR_VSUB) emit_byte(b, 0xF9);
        else emit_byte(b, 0xD5);
    } else if (elem_sz == 4) {
        if (inst->op == IR_VMUL) {
            emit_byte(b, 0x38);
            emit_byte(b, 0x40);
        } else
            emit_byte(b, (inst->op == IR_VSUB) ? 0xFA : 0xFE);
    } else
        emit_byte(b, (inst->op == IR_VSUB) ? 0xFB : 0xD4);
    if (src_is_mem) emit_modrm_disp(b, dst_xmm, rm, off);
    else emit_modrm(b, 3, dst_xmm, rm);
}

/* Prologue: copy incoming arg registers into the apply_args block at
 * [rsp+base], before the param dance clobbers them.  GCC emits this at
 * function entry (expand_builtin_apply_args). */
static void emit_fill_apply_args(Buffer *b, int base) {
    emit_store_rsp_off(b, REG_RAX, base + APPLY_ARGS_RAX);
    emit_store_rsp_off(b, REG_RDX, base + APPLY_ARGS_RDX);
    emit_store_rsp_off(b, REG_RCX, base + APPLY_ARGS_RCX);
    emit_store_rsp_off(b, REG_RSI, base + APPLY_ARGS_RSI);
    emit_store_rsp_off(b, REG_RDI, base + APPLY_ARGS_RDI);
    emit_store_rsp_off(b, REG_R8,  base + APPLY_ARGS_R8);
    emit_store_rsp_off(b, REG_R9,  base + APPLY_ARGS_R9);
    for (int x = 0; x < 8; x++)
        emit_sse_store_rsp_off(b, x, base + APPLY_ARGS_XMM + 16 * x);
    /* Incoming stack args: after push %rbp / mov %rbp,%rsp they live at
     * [rbp+16] (return address at +8). */
    /* R11 is not an incoming argument register on SysV or Win64.  RCX is
     * the first Win64 argument, and overwriting it here landed in the
     * parameter home that the prologue saves immediately afterwards. */
    emit_lea_rbp(b, REG_R11, 16);
    emit_store_rsp_off(b, REG_R11, base + 0);
}

static void emit_builtin_apply_args(Buffer *b, const IRInst *inst, const RAResult *ra,
                                    int dr, int apply_args_rbp_off) {
    int target = (dr >= 0) ? dr : REG_RAX;
    emit_lea_rbp(b, target, apply_args_rbp_off);
    if (dr < 0)
        spill_if_needed(b, inst->dst, REG_RAX, ra);
}

static void emit_builtin_apply(Buffer *b, const IRInst *inst, const RAResult *ra,
                               int dr, int result_rbp_off, int saved_sp_rbp_off) {
    /* Stash operands in the result slot first so later ensure_reg moves
     * cannot clobber an SSA home that aliases r10/r11/rcx. */
    ensure_reg(b, inst->call_args[0], REG_RAX, ra);
    emit_store_spill(b, REG_RAX, result_rbp_off + 0);
    ensure_reg(b, inst->call_args[1], REG_RAX, ra);
    emit_store_spill(b, REG_RAX, result_rbp_off + 8);
    ensure_reg(b, inst->call_args[2], REG_RAX, ra);
    emit_store_spill(b, REG_RAX, result_rbp_off + 16);

    emit_store_spill(b, REG_RSP, saved_sp_rbp_off);

    emit_load_spill(b, REG_R11, result_rbp_off + 0);  /* function */
    emit_load_spill(b, REG_R10, result_rbp_off + 8);  /* arguments */
    emit_load_spill(b, REG_RCX, result_rbp_off + 16); /* size */

    emit_mov_rr(b, REG_RDX, REG_RCX);
    emit_add_imm32(b, REG_RCX, 15);
    emit_and_imm32(b, REG_RCX, (int32_t)-16);
    emit_sub_rr(b, REG_RSP, REG_RCX);

    /* Copy `size` bytes of stack arguments onto the outgoing stack.
     * GCC: allocate_dynamic_stack_space + emit_block_move from the saved
     * incoming arg pointer (block[0]). */
    emit_load_base_off(b, REG_RSI, REG_R10, 0);
    emit_mov_rr(b, REG_RDI, REG_RSP);
    emit_mov_rr(b, REG_RCX, REG_RDX);
    emit_byte(b, 0xFC); /* cld — SysV requires DF clear at calls */
    emit_byte(b, 0xF3);
    emit_byte(b, 0xA4); /* rep movsb */

    emit_load_base_off(b, REG_RAX, REG_R10, APPLY_ARGS_RAX);
    emit_load_base_off(b, REG_RDX, REG_R10, APPLY_ARGS_RDX);
    emit_load_base_off(b, REG_RCX, REG_R10, APPLY_ARGS_RCX);
    emit_load_base_off(b, REG_RSI, REG_R10, APPLY_ARGS_RSI);
    emit_load_base_off(b, REG_RDI, REG_R10, APPLY_ARGS_RDI);
    emit_load_base_off(b, REG_R8,  REG_R10, APPLY_ARGS_R8);
    emit_load_base_off(b, REG_R9,  REG_R10, APPLY_ARGS_R9);
    for (int x = 0; x < 8; x++)
        emit_sse_movaps_base_off(b, x, REG_R10, APPLY_ARGS_XMM + 16 * x, 0);

    emit_indirect_call(b, REG_R11);

    emit_store_spill(b, REG_RAX, result_rbp_off + APPLY_RES_RAX);
    emit_store_spill(b, REG_RDX, result_rbp_off + APPLY_RES_RDX);
    emit_store_spill(b, REG_RSI, result_rbp_off + APPLY_RES_RSI);
    emit_store_spill(b, REG_RDI, result_rbp_off + APPLY_RES_RDI);
    emit_sse_movaps_base_off(b, 0, REG_RBP, result_rbp_off + APPLY_RES_XMM0, 1);
    emit_sse_movaps_base_off(b, 1, REG_RBP, result_rbp_off + APPLY_RES_XMM1, 1);

    emit_load_spill(b, REG_RSP, saved_sp_rbp_off);

    int target = (dr >= 0) ? dr : REG_RAX;
    emit_lea_rbp(b, target, result_rbp_off);
    if (dr < 0)
        spill_if_needed(b, inst->dst, REG_RAX, ra);
}

static void emit_builtin_return(Buffer *b, const IRInst *inst, const RAResult *ra,
                                int stack_size, const int cs_used[7], int has_dyn_alloca,
                                int omit_fp) {
    ensure_reg(b, inst->call_args[0], REG_R10, ra);
    emit_load_base_off(b, REG_RAX, REG_R10, APPLY_RES_RAX);
    emit_load_base_off(b, REG_RDX, REG_R10, APPLY_RES_RDX);
    emit_load_base_off(b, REG_RSI, REG_R10, APPLY_RES_RSI);
    emit_load_base_off(b, REG_RDI, REG_R10, APPLY_RES_RDI);
    emit_sse_movaps_base_off(b, 0, REG_R10, APPLY_RES_XMM0, 0);
    emit_sse_movaps_base_off(b, 1, REG_R10, APPLY_RES_XMM1, 0);
    emit_epilogue(b, stack_size, cs_used, has_dyn_alloca, omit_fp);
}

/* va_list field offsets matching the SysV AMD64 __va_list_tag layout
 * (defined in ast.c).  gp_offset and fp_offset are 4-byte unsigned ints;
 * overflow_arg_area and reg_save_area are 8-byte pointers. */
#define VA_GP_OFF   0
#define VA_FP_OFF   4
#define VA_OV_OFF   8
#define VA_REG_OFF  16

/* ap_frame_off != 0 → va_list at [rbp+ap_frame_off] (gcc -O0 style);
 * otherwise ap_reg holds &va_list. */
static int va_field_base(int ap_reg, int ap_frame_off) {
    return ap_frame_off ? REG_RBP : ap_reg;
}
static int va_field_off(int ap_frame_off, int field) {
    return ap_frame_off ? ap_frame_off + field : field;
}

/* Implement `va_start(ap, last)`: fill the four va_list fields.  The initial
 * offsets (gp_offset, fp_offset, overflow_arg_off) are passed in; they are
 * computed once per function from its named-arg layout.  reg_save_area is
 * the 176-byte save area at the bottom of the frame, addressed as
 * [rbp + reg_save_rbp_off] so it stays valid after IR_DYN_ALLOCA moves rsp.
 * When ap_frame_off != 0 the list is a local slot — write fields directly. */
static void emit_va_start(Buffer *b, const IRInst *inst, const RAResult *ra,
                          int gp_offset, int fp_offset, int overflow_off,
                          int reg_save_rbp_off, int ap_frame_off) {
    int ap_reg = REG_RAX;
    if (target_current()->os == TOS_WINDOWS) {
        /* Win64 va_list is one pointer.  When ap is a folded frame local,
         * write the cursor to [rbp+ap_frame_off]; otherwise ap_reg holds &ap.
         * The old path always stored through RAX, which the param dance often
         * left holding a named-arg value (e.g. 1) -> ACCESS_VIOLATION. */
        if (!ap_frame_off) {
            int ap = inst->call_args[0];
            ensure_reg(b, ap, REG_RAX, ra);
        }
        int base = va_field_base(ap_reg, ap_frame_off);
        int off = va_field_off(ap_frame_off, 0);
        emit_lea_rbp(b, REG_RCX, overflow_off);
        emit_store_base_off(b, base, REG_RCX, off);
        return;
    }
    if (!ap_frame_off) {
        int ap = inst->call_args[0];
        ensure_reg(b, ap, REG_RAX, ra);
    }
    int base = va_field_base(ap_reg, ap_frame_off);
    if (ap_frame_off) {
        emit_store_imm_disp(b, REG_RBP, gp_offset,
                            va_field_off(ap_frame_off, VA_GP_OFF), 4);
        emit_store_imm_disp(b, REG_RBP, fp_offset,
                            va_field_off(ap_frame_off, VA_FP_OFF), 4);
    } else {
        emit_mov_imm(b, REG_RCX, gp_offset);
        emit_store_base_off32(b, base, REG_RCX, VA_GP_OFF);
        emit_mov_imm(b, REG_RCX, fp_offset);
        emit_store_base_off32(b, base, REG_RCX, VA_FP_OFF);
    }
    emit_lea_rbp(b, REG_RCX, overflow_off);
    emit_store_base_off(b, base, REG_RCX, va_field_off(ap_frame_off, VA_OV_OFF));
    emit_lea_rbp(b, REG_RCX, reg_save_rbp_off);
    emit_store_base_off(b, base, REG_RCX, va_field_off(ap_frame_off, VA_REG_OFF));
}

static void emit_copy_bytes(Buffer *b, int dst_ptr, int src_ptr, int nbytes) {
    int off = 0;
    while (off + 8 <= nbytes) {
        emit_load_base_off(b, REG_RAX, src_ptr, off);
        emit_store_base_off(b, dst_ptr, REG_RAX, off);
        off += 8;
    }
    if (off + 4 <= nbytes) {
        emit_load_disp(b, REG_RAX, src_ptr, off, 4, 1);
        emit_store_disp(b, dst_ptr, REG_RAX, off, 4);
        off += 4;
    }
    if (off + 2 <= nbytes) {
        emit_load_disp(b, REG_RAX, src_ptr, off, 2, 1);
        emit_store_disp(b, dst_ptr, REG_RAX, off, 2);
        off += 2;
    }
    if (off < nbytes) {
        emit_load_disp(b, REG_RAX, src_ptr, off, 1, 1);
        emit_store_disp(b, dst_ptr, REG_RAX, off, 1);
        off += 1;
    }
}

/* Implement `va_arg(ap, T)`.  Walks the register-save area while the per-class
 * offset lasts, then falls back to the overflow (stack) area.  Branches on the
 * requested type class (GP vs FP) using inline-patched forward branches.
 *
 * Layout of the save area (addressed as rsp + byte offset, rsp constant):
 *   [rsp+0..+40]   rdi,rsi,rdx,rcx,r8,r9   (8 bytes each, GP regs)
 *   [rsp+48..+176] xmm0-xmm7               (16 bytes each, FP regs)
 * reg_save_area = rsp is filled by va_start. */
static void emit_va_arg(Buffer *b, const IRFunction *fn, const IRInst *inst,
                        const RAResult *ra, const RAResult *ra_xmm,
                        int gp_spill_area, const int *ld_off, int ap_frame_off) {
    int ap_reg = REG_RAX;
    if (!ap_frame_off)
        ensure_reg(b, inst->call_args[0], REG_RAX, ra);
    int base = va_field_base(ap_reg, ap_frame_off);
    int dst = inst->dst;
    int is_float = inst->is_float;

    if (target_current()->os == TOS_WINDOWS) {
        /* Same frame-local vs pointer split as emit_va_start. */
        int ap_base = va_field_base(ap_reg, ap_frame_off);
        int ap_off = va_field_off(ap_frame_off, 0);
        /* 1. Load current cursor into RDX */
        emit_load_base_off(b, REG_RDX, ap_base, ap_off);

        /* 2. Advance cursor by 8 and store back to *ap */
        emit_mov_rr(b, REG_R11, REG_RDX);
        emit_add_imm32(b, REG_R11, 8);
        emit_store_base_off(b, ap_base, REG_R11, ap_off);

        /* 3. Fetch argument */
        if (inst->imm > 0 && inst->call_nargs >= 2 && inst->call_args[1] >= 0) {
            int nbytes = (int)inst->imm;
            int destv = inst->call_args[1];
            ensure_reg(b, destv, REG_R10, ra);
            if (nbytes == 1 || nbytes == 2 || nbytes == 4 || nbytes == 8) {
                emit_copy_bytes(b, REG_R10, REG_RDX, nbytes);
            } else {
                emit_load_base_off(b, REG_R11, REG_RDX, 0);
                emit_copy_bytes(b, REG_R10, REG_R11, nbytes);
            }
            if (dst >= 0) {
                int dr = (ra && dst < ra->num_values) ? ra->reg[dst] : -1;
                if (dr >= 0) {
                    if (dr != REG_R10) emit_mov_rr(b, dr, REG_R10);
                } else {
                    spill_if_needed(b, dst, REG_R10, ra);
                }
            }
        } else if (is_float) {
            int dr = (ra_xmm && dst >= 0 && dst < ra_xmm->num_values) ? ra_xmm->reg[dst] : -1;
            int target_xmm = (dr >= 0) ? dr : 0;
            int w = inst->width ? inst->width : 8;
            emit_sse_load_disp(b, target_xmm, REG_RDX, 0, w == 4);
            if (dr < 0 && dst >= 0) {
                spill_if_needed_xmm(b, dst, target_xmm, ra_xmm, gp_spill_area);
            }
        } else {
            int dr = (ra && dst >= 0 && dst < ra->num_values) ? ra->reg[dst] : -1;
            int target_gp = (dr >= 0) ? dr : REG_RAX;
            int w = inst->width ? inst->width : 8;
            emit_load_disp(b, target_gp, REG_RDX, 0, w, inst->is_unsigned);
            if (dr < 0 && dst >= 0) {
                spill_if_needed(b, dst, target_gp, ra);
            }
        }
        return;
    }

    if (dst >= 0 && value_is_ld(fn, dst)) {
        /* long double (X87 class): always passed on the stack. */
        emit_load_base_off(b, REG_R11, base,
                           va_field_off(ap_frame_off, VA_OV_OFF));
        emit_add_imm32(b, REG_R11, 15);
        emit_rex_wrb(b, 1, 0, REG_R11);
        emit_byte(b, 0x83);
        emit_modrm(b, 3, 4, REG_R11 & 7); /* and $~15, %r11 */
        emit_byte(b, 0xF0);

        /* Load 2 qwords from [R11] into [rbp + ld_off[dst]] */
        emit_load_base_off(b, REG_RDX, REG_R11, 0);
        emit_store_spill(b, REG_RDX, ld_off[dst]);
        emit_load_base_off(b, REG_RDX, REG_R11, 8);
        emit_store_spill(b, REG_RDX, ld_off[dst] + 8);

        /* Advance overflow_arg_area by 16 and save */
        emit_add_imm32(b, REG_R11, 16);
        emit_store_base_off(b, base, REG_R11,
                            va_field_off(ap_frame_off, VA_OV_OFF));
        return;
    }

    /* INTEGER-class aggregate: copy `imm` bytes from the GP save area (or
     * overflow) into the caller-provided slot in call_args[1], then return
     * that pointer. */
    if (!is_float && inst->imm > 0 && inst->call_nargs >= 2
        && inst->call_args[1] >= 0) {
        int nbytes = (int)inst->imm;
        int n8 = (nbytes + 7) / 8;
        if (n8 < 1) n8 = 1;
        int destv = inst->call_args[1];
        ensure_reg(b, destv, REG_RSI, ra);
        int ov_step = (nbytes + 7) & ~7;
        if (ov_step < 8) ov_step = 8;
        int ov_align = 8;
        if (inst->align16 >= 16) ov_align = inst->align16;
        else if (inst->align16) ov_align = 16;
        /* Do not bump overflow alignment from size: `struct { char x[32]; }`
         * is MEMORY with align 1.  type_stack_align already reports 32/64
         * for real YMM/ZMM / aligned(32) types. */

        /* YMM (SSE class, one register) always lives in the overflow area —
         * the GP/XMM save area is only 16 bytes per slot.  32-byte INTEGER
         * MEMORY structs must not take this path (va_arg_22 A32). */
        if (!inst->force_stack && (inst->float_imm & 0x10)
            && (nbytes == 32 || nbytes == 64)) {
            emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF));
            emit_add_imm32(b, REG_R11, ov_align - 1);
            emit_and_imm32(b, REG_R11, (int32_t)-ov_align);
            if (nbytes == 64 && host_has_avx512f()) {
                emit_evex_vmovups_mem(b, 0, REG_R11, 0, 0);
                emit_evex_vmovups_mem(b, 0, REG_RSI, 0, 1);
            } else {
                emit_vmovups_mem(b, 0, REG_R11, 0, 0);
                emit_vmovups_mem(b, 0, REG_RSI, 0, 1);
                if (nbytes == 64) {
                    emit_vmovups_mem(b, 0, REG_R11, 32, 0);
                    emit_vmovups_mem(b, 0, REG_RSI, 32, 1);
                }
            }
            emit_add_imm32(b, REG_R11, nbytes);
            emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
            if (dst >= 0) {
                if (ra && dst < ra->num_values && ra->reg[dst] >= 0
                    && ra->reg[dst] < 16) {
                    int dr = ra->reg[dst];
                    if (dr != REG_RSI) emit_mov_rr(b, dr, REG_RSI);
                } else {
                    spill_if_needed(b, dst, REG_RSI, ra);
                }
            }
            return;
        }

        /* SSE+SSEUP aggregate (`struct { __m128 x; }`): one XMM, 16 bytes.
         * `{double; long}` is SSE+INTEGER (float_imm==1, no 0x10). */
        if (!inst->force_stack && (inst->float_imm & 0x10) && nbytes == 16) {
            emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, VA_FP_OFF));
            emit_cmp_imm32(b, REG_RCX, 176 - 16);
            size_t jae_ov = emit_jcc_rel32(b, 0x87); /* JA overflow */
            emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_REG_OFF));
            emit_add_rr(b, REG_R11, REG_RCX);
            emit_movups_load_disp(b, 0, REG_R11, 0);
            emit_movups_store_disp(b, REG_RSI, 0, 0);
            emit_add_imm32(b, REG_RCX, 16);
            emit_store_base_off32(b, base, REG_RCX, va_field_off(ap_frame_off, VA_FP_OFF));
            size_t jmp_end = emit_jmp_rel32(b);
            size_t ov_off = b->len;
            patch_rel32(b, jae_ov, ov_off);
            emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF));
            emit_add_imm32(b, REG_R11, 15);
            emit_and_imm32(b, REG_R11, (int32_t)-16);
            emit_movups_load_disp(b, 0, REG_R11, 0);
            emit_movups_store_disp(b, REG_RSI, 0, 0);
            emit_add_imm32(b, REG_R11, 16);
            emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
            patch_rel32(b, jmp_end, b->len);
            if (dst >= 0) {
                if (ra && dst < ra->num_values && ra->reg[dst] >= 0
                    && ra->reg[dst] < 16) {
                    int dr = ra->reg[dst];
                    if (dr != REG_RSI) emit_mov_rr(b, dr, REG_RSI);
                } else {
                    spill_if_needed(b, dst, REG_RSI, ra);
                }
            }
            return;
        }

        int num_gp = 0, num_fp = 0;
        for (int i = 0; i < n8; i++) {
            if ((inst->float_imm >> i) & 1) num_fp++;
            else num_gp++;
        }

        if (!inst->force_stack && n8 <= 2) {
            size_t jae_gp = 0, jae_fp = 0;
            if (num_gp > 0) {
                emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, VA_GP_OFF));
                emit_cmp_imm32(b, REG_RCX, 48 - 8 * num_gp);
                jae_gp = emit_jcc_rel32(b, 0x87); /* JA overflow */
            }
            if (num_fp > 0) {
                emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, VA_FP_OFF));
                emit_cmp_imm32(b, REG_RCX, 176 - 16 * num_fp);
                jae_fp = emit_jcc_rel32(b, 0x87); /* JA overflow */
            }
            for (int i = 0; i < n8; i++) {
                int is_sse = (inst->float_imm >> i) & 1;
                int off_field = is_sse ? VA_FP_OFF : VA_GP_OFF;
                emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, off_field));
                emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_REG_OFF));
                emit_add_rr(b, REG_R11, REG_RCX);
                emit_load_base_off(b, REG_RDX, REG_R11, 0);
                emit_store_base_off(b, REG_RSI, REG_RDX, i * 8);
                emit_add_imm32(b, REG_RCX, is_sse ? 16 : 8);
                emit_store_base_off32(b, base, REG_RCX, va_field_off(ap_frame_off, off_field));
            }
            size_t jmp_end = emit_jmp_rel32(b);
            size_t ov_off = b->len;
            if (num_gp > 0) patch_rel32(b, jae_gp, ov_off);
            if (num_fp > 0) patch_rel32(b, jae_fp, ov_off);
            emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF));
            if (ov_align >= 16) {
                emit_add_imm32(b, REG_R11, ov_align - 1);
                emit_and_imm32(b, REG_R11, (int32_t)-ov_align);
            }
            for (int i = 0; i < n8; i++) {
                emit_load_base_off(b, REG_RDX, REG_R11, i * 8);
                emit_store_base_off(b, REG_RSI, REG_RDX, i * 8);
            }
            emit_add_imm32(b, REG_R11, ov_step);
            emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
            patch_rel32(b, jmp_end, b->len);
        } else {
            /* MEMORY-class struct: SysV copies eightbytes from the overflow
             * stack (including aggregates larger than 16 bytes). */
            emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF));
            if (ov_align >= 16) {
                emit_add_imm32(b, REG_R11, ov_align - 1);
                emit_and_imm32(b, REG_R11, (int32_t)-ov_align);
            }
            for (int i = 0; i < n8; i++) {
                emit_load_base_off(b, REG_RDX, REG_R11, i * 8);
                emit_store_base_off(b, REG_RSI, REG_RDX, i * 8);
            }
            emit_add_imm32(b, REG_R11, ov_step);
            emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
        }
        if (dst >= 0) {
            if (ra && dst < ra->num_values && ra->reg[dst] >= 0
                && ra->reg[dst] < 16) {
                int dr = ra->reg[dst];
                if (dr != REG_RSI) emit_mov_rr(b, dr, REG_RSI);
            } else {
                spill_if_needed(b, dst, REG_RSI, ra);
            }
        }
        return;
    }

    if (!is_float) {
        /* ---------------- GP class ---------------- */
        emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, VA_GP_OFF)); /* ecx = gp_offset */
        emit_cmp_imm_w(b, REG_RCX, 48, 4);
        size_t jae_ov = emit_jcc_rel32(b, 0x83); /* JAE overflow_path */
        /* register path: load from [reg_save_area + gp_offset].
         * The save-area pointer is a field of this va_list, which may refer
         * to another frame, so it cannot be replaced with this function's
         * reg-save slot. */
        emit_load_base_off(b, REG_R11, base,
                           va_field_off(ap_frame_off, VA_REG_OFF));
        emit_load_sib(b, REG_RDX, REG_R11, REG_RCX, 0, 0, 8, 1);
        emit_arith_imm_w(b, 0, REG_RCX, 8, 4);
        emit_store_base_off32(b, base, REG_RCX, va_field_off(ap_frame_off, VA_GP_OFF));
        size_t jmp_end = emit_jmp_rel32(b);
        /* overflow_path: load from [overflow_arg_area], advance by 8 */
        size_t ov_off = b->len;
        patch_rel32(b, jae_ov, ov_off);
        emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF)); /* r11 = overflow */
        emit_load_base_off(b, REG_RDX, REG_R11, 0);         /* rdx = *[overflow] */
        emit_add_imm32(b, REG_R11, 8);
        emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
        /* end: */
        patch_rel32(b, jmp_end, b->len);
        /* move loaded value (RDX) into dst home / spill */
        if (dst >= 0) {
            if (ra && dst < ra->num_values && ra->reg[dst] >= 0
                && ra->reg[dst] < 16) {
                int dr = ra->reg[dst];
                if (dr != REG_RDX) emit_mov_rr(b, dr, REG_RDX);
            } else {
                spill_if_needed(b, dst, REG_RDX, ra);
            }
        }
    } else {
        /* ---------------- FP class ---------------- */
        int w16 = dst >= 0 && value_is_xmm16(fn, dst);
        emit_load_base_off32(b, REG_RCX, base, va_field_off(ap_frame_off, VA_FP_OFF)); /* ecx = fp_offset */
        emit_cmp_imm32(b, REG_RCX, 176);
        size_t jae_ov = emit_jcc_rel32(b, 0x83); /* JAE overflow_path */
        /* register path: load FP from [reg_save_area + fp_offset] */
        emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_REG_OFF)); /* r11 = save_area */
        emit_add_rr(b, REG_R11, REG_RCX); /* r11 = save_area + fp_offset */
        if (w16) emit_movups_load_disp(b, 0, REG_R11, 0);
        else emit_sse_load_base_off(b, 0, REG_R11, 0); /* xmm0 = *[r11] (movsd) */
        emit_add_imm32(b, REG_RCX, 16);
        emit_store_base_off32(b, base, REG_RCX, va_field_off(ap_frame_off, VA_FP_OFF));
        size_t jmp_end = emit_jmp_rel32(b);
        /* overflow_path: 16-byte SSE is 16-aligned and consumes 16 bytes;
         * scalar float/double consume 8. */
        size_t ov_off = b->len;
        patch_rel32(b, jae_ov, ov_off);
        emit_load_base_off(b, REG_R11, base, va_field_off(ap_frame_off, VA_OV_OFF)); /* r11 = overflow */
        if (w16) {
            emit_add_imm32(b, REG_R11, 15);
            emit_and_imm32(b, REG_R11, (int32_t)-16);
            emit_movups_load_disp(b, 0, REG_R11, 0);
            emit_add_imm32(b, REG_R11, 16);
        } else {
            emit_sse_load_base_off(b, 0, REG_R11, 0); /* xmm0 = *[overflow] */
            emit_add_imm32(b, REG_R11, 8);
        }
        emit_store_base_off(b, base, REG_R11, va_field_off(ap_frame_off, VA_OV_OFF));
        /* end: */
        patch_rel32(b, jmp_end, b->len);
        if (dst >= 0) {
            if (ra_xmm && dst < ra_xmm->num_values && ra_xmm->reg[dst] >= 0
                && ra_xmm->reg[dst] < 16) {
                int dr = ra_xmm->reg[dst];
                if (dr != 0) emit_sse_mov_rr(b, dr, 0);
            } else {
                spill_if_needed_xmm(b, dst, 0, ra_xmm, gp_spill_area);
            }
        }
    }
}

/* Map codegen Reg enum → DWARF x86-64 register number. */
static int reg_to_dwarf(int r) {
    static const int map[16] = {
        /* RAX RCX RDX RBX RSP RBP RSI RDI */
           0,   2,   1,   3,   7,   6,   4,   5,
        /* R8  R9  R10 R11 R12 R13 R14 R15 */
           8,   9,  10,  11,  12,  13,  14,  15
    };
    if (r >= 0 && r < 16) return map[r];
    return -1;
}

/* Where did register allocation put SSA value `v`?  Fills a DWARF location
 * description: a machine register, or the rbp-relative spill slot it was
 * assigned.  Yields DBG_LOC_NONE when `v` has no home — the value's defining
 * instruction was optimized away, so the variable is unavailable here.
 *
 * A unique-def ADDR of a pinned alloca (or ADDR+const / COPY of one) is
 * rematerialized as DBG_LOC_FBREG_VALUE: the pointer's value is the
 * frame address itself.  isel often folds that tree into [rbp+off] and
 * never writes the ADDR dest, so a register/spill home would be stale. */
static void value_home(const IRFunction *fn, int v, int gp_spill_area,
                       const int *def, const int *alloca_off,
                       DebugLocKind *kind, int *rbp_offset, int *dwarf_reg) {
    *kind = DBG_LOC_NONE;
    *rbp_offset = 0;
    *dwarf_reg = -1;
    if (v < 0) return;

    if (def && alloca_off) {
        int off = 0;
        if (fold_ptr_off(fn, def, alloca_off, v, &off, 0) && off != 0) {
            *kind = DBG_LOC_FBREG_VALUE;
            *rbp_offset = off;
            return;
        }
    }

    if (value_is_float_class(fn, v)) {
        const RAResult *ra_xmm = (const RAResult *)fn->ra_xmm;
        if (!ra_xmm || v >= ra_xmm->num_values) return;
        if (ra_xmm->reg[v] >= 0) {
            *kind = DBG_LOC_REG;
            *dwarf_reg = 17 + ra_xmm->reg[v];   /* DWARF xmm0 == 17 */
        } else {
            *kind = DBG_LOC_FBREG;
            *rbp_offset = spill_offset_xmm(ra_xmm->spill_slot[v], gp_spill_area);
        }
        return;
    }

    const RAResult *ra = (const RAResult *)fn->ra;
    if (!ra || v >= ra->num_values) return;
    if (ra->reg[v] >= 0) {
        *kind = DBG_LOC_REG;
        *dwarf_reg = reg_to_dwarf(ra->reg[v]);
        if (*dwarf_reg < 0) *kind = DBG_LOC_NONE;
    } else if (ra->remat && ra->remat[v]) {
        *kind = DBG_LOC_NONE;
    } else if (ra->spill_slot[v] >= 0) {
        *kind = DBG_LOC_FBREG;
        *rbp_offset = spill_offset(ra->spill_slot[v]);
    }
}

/* Append one location-list entry to a debug variable. */
static void dbg_var_add_range(DebugVar *dv, size_t pc_start, size_t pc_end,
                              DebugLocKind kind, int rbp_offset, int dwarf_reg,
                              int64_t const_imm) {
    if (kind == DBG_LOC_NONE || pc_end <= pc_start) return;
    if (dv->num_ranges >= dv->cap_ranges) {
        dv->cap_ranges = dv->cap_ranges ? dv->cap_ranges * 2 : 4;
        dv->ranges = xrealloc(dv->ranges,
                              dv->cap_ranges * sizeof(DebugLocRange));
    }
    DebugLocRange *r = &dv->ranges[dv->num_ranges++];
    r->pc_start = pc_start;
    r->pc_end = pc_end;
    r->loc_kind = kind;
    r->rbp_offset = rbp_offset;
    r->dwarf_reg = dwarf_reg;
    r->const_imm = const_imm;
}

/* DWARF expression builders for DW_AT_call_value. */
static void cv_u8(Buffer *b, uint8_t v) {
    buffer_putc(b, v);
}
static void cv_uleb(Buffer *b, uint64_t v) {
    do {
        uint8_t byte = v & 0x7f;
        v >>= 7;
        if (v) byte |= 0x80;
        cv_u8(b, byte);
    } while (v);
}
static void cv_sleb(Buffer *b, int64_t v) {
    int more = 1;
    while (more) {
        uint8_t byte = v & 0x7f;
        v >>= 7;
        int sign = (byte & 0x40) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) more = 0;
        else byte |= 0x80;
        cv_u8(b, byte);
    }
}

#define CV_OP_consts       0x11
#define CV_OP_plus         0x22
#define CV_OP_minus        0x1c
#define CV_OP_neg          0x29
#define CV_OP_lit0         0x30
#define CV_OP_reg0         0x50
#define CV_OP_entry_value  0xa3

static void cv_entry_reg(Buffer *b, int dwarf_reg) {
    /* DW_OP_entry_value's inner expression describes where the value lives at
     * the call site. gdb 8.2 only accepts a SINGLE DW_OP_reg* op there —
     * "DW_OP_entry_value is supported only for single DW_OP_reg*". For
     * registers 0..31 a single DW_OP_regN (0x50+n) satisfies that; for higher
     * (XMM) registers we must use DW_OP_regx, which gdb rejects inside
     * entry_value — but those are rare as call args, so we fall back to
     * regx and accept the gdb limitation for XMM args. */
    Buffer inner; buffer_init(&inner);
    if (dwarf_reg >= 0 && dwarf_reg <= 31)
        cv_u8(&inner, (uint8_t)(CV_OP_reg0 + dwarf_reg));
    else {
        cv_u8(&inner, 0x90); /* DW_OP_regx */
        cv_uleb(&inner, (uint64_t)dwarf_reg);
    }
    cv_u8(b, CV_OP_entry_value);
    cv_uleb(b, inner.len);
    buffer_append(b, inner.data, inner.len);
    buffer_free(&inner);
}

/* Is SSA `v` the live value of formal parameter with SysV index `param_idx`
 * just before instruction index `at`? */
/* Resolve the alloca slot an SSA value points to: if the value is an
 * IR_ADDR, return its alloca_slot operand; if it is an IR_Load from a
 * slot whose defining STORE used an IR_ADDR, resolve transitively. */
static int resolve_alloca_slot(const IRFunction *fn, IRValue v, size_t at) {
    if (v < 0) return -1;
    for (size_t i = at; i > 0; ) {
        i--;
        const IRInst *ins = &fn->insts.data[i];
        if (ins->dst != v) continue;
        if (ins->op == IR_ADDR) return ins->a;
        if (ins->op == IR_LOAD) return resolve_alloca_slot(fn, ins->a, i);
        return -1;
    }
    return -1;
}

static int ssa_is_param(const IRFunction *fn, IRValue v, int param_idx, size_t at) {
    if (v < 0 || param_idx < 0) return 0;
    int dbg_i = -1;
    for (size_t i = 0; i < fn->num_dbg_vars; i++) {
        if (fn->dbg_vars[i].kind == IR_DBG_PARAM
            && fn->dbg_vars[i].param_idx == param_idx) {
            dbg_i = (int)i;
            break;
        }
    }
    if (dbg_i < 0) {
        for (size_t i = 0; i < at && i < fn->insts.len; i++) {
            const IRInst *ins = &fn->insts.data[i];
            if (ins->op == IR_PARAM && (int)ins->imm == param_idx && ins->dst == v)
                return 1;
        }
        return 0;
    }
    /* Walk backwards from `at`. The value is the parameter's if it traces
     * back to the IR_PARAM def, following IR_DBG_VALUE markers AND the
     * spill/reload cycle (IR_STORE to alloca slot, IR_LOAD from it) that -O0
     * emits for pinned parameters. */
    for (size_t i = at; i > 0; ) {
        i--;
        const IRInst *ins = &fn->insts.data[i];
        if (ins->op == IR_DBG_VALUE && (int)ins->imm == dbg_i)
            return ins->a == v;
        if (ins->op == IR_PARAM && (int)ins->imm == param_idx && ins->dst == v)
            return 1;
        /* IR_LOAD dst, slot / IR_LOAD_PTR dst, ptr — dst is a reload of what
         * was stored at an alloca slot. Resolve the slot both values refer
         * to (following IR_ADDR) and check if a STORE to that slot wrote the
         * parameter value. */
        if ((ins->op == IR_LOAD || ins->op == IR_LOAD_PTR) && ins->dst == v) {
            int slot = resolve_alloca_slot(fn, ins->a, i);
            if (slot < 0) return 0;
            /* Find the last STORE/STORE_PTR whose address resolves to this slot. */
            for (size_t j = i; j > 0; ) {
                j--;
                const IRInst *s = &fn->insts.data[j];
                if ((s->op == IR_STORE || s->op == IR_STORE_PTR)
                    && resolve_alloca_slot(fn, s->a, j) == slot)
                    return ssa_is_param(fn, s->b, param_idx, j);
            }
            return 0;
        }
    }
    return 0;
}

static int find_param_for_ssa(const IRFunction *fn, IRValue v, size_t at) {
    for (size_t i = 0; i < fn->num_dbg_vars; i++) {
        if (fn->dbg_vars[i].kind != IR_DBG_PARAM) continue;
        if (ssa_is_param(fn, v, fn->dbg_vars[i].param_idx, at))
            return fn->dbg_vars[i].param_idx;
    }
    /* Fall back: IR_PARAM result itself. */
    for (size_t i = 0; i < at && i < fn->insts.len; i++) {
        const IRInst *ins = &fn->insts.data[i];
        if (ins->op == IR_PARAM && ins->dst == v) return (int)ins->imm;
    }
    return -1;
}

static const IRInst *find_def(const IRFunction *fn, IRValue v, size_t at) {
    if (v < 0) return NULL;
    for (size_t i = at; i > 0; ) {
        i--;
        if (fn->insts.data[i].dst == v) return &fn->insts.data[i];
    }
    return NULL;
}

/* Synthesize a DW_AT_call_value expression for SSA `v`.  Prefer describing
 * it in terms of DW_OP_entry_value of formal parameters (so outer frames
 * survive caller-saved clobbers), falling back to a literal when possible.
 * Returns 1 on success. */
static int synth_call_value(const IRFunction *fn, IRValue v, size_t at,
                            const int *param_entry_dwarf, int nparams,
                            Buffer *out, int depth) {
    if (depth > 16 || v < 0) return 0;
    int pidx = find_param_for_ssa(fn, v, at);
    if (pidx >= 0 && pidx < nparams && param_entry_dwarf[pidx] >= 0) {
        cv_entry_reg(out, param_entry_dwarf[pidx]);
        return 1;
    }
    const IRInst *def = find_def(fn, v, at);
    if (!def) return 0;
    switch (def->op) {
    case IR_CONST:
        if (def->imm >= 0 && def->imm <= 31) {
            cv_u8(out, (uint8_t)(CV_OP_lit0 + def->imm));
        } else {
            cv_u8(out, CV_OP_consts);
            cv_sleb(out, (int64_t)def->imm);
        }
        return 1;
    case IR_LOAD: {
        /* -O0 reload from a stack slot — trace what was stored there. */
        int slot = def->a;
        for (size_t i = at; i > 0; ) {
            i--;
            const IRInst *s = &fn->insts.data[i];
            if (s->op == IR_STORE && s->a == slot)
                return synth_call_value(fn, s->b, i, param_entry_dwarf,
                                        nparams, out, depth + 1);
        }
        return 0;
    }
    case IR_COPY:
    case IR_SEXT:
    case IR_ZEXT:
    case IR_TRUNC:
        return synth_call_value(fn, def->a, at, param_entry_dwarf, nparams,
                                out, depth + 1);
    case IR_NEG: {
        if (!synth_call_value(fn, def->a, at, param_entry_dwarf, nparams,
                              out, depth + 1))
            return 0;
        cv_u8(out, CV_OP_neg);
        return 1;
    }
    case IR_ADD:
    case IR_SUB: {
        if (!synth_call_value(fn, def->a, at, param_entry_dwarf, nparams,
                              out, depth + 1))
            return 0;
        if (!synth_call_value(fn, def->b, at, param_entry_dwarf, nparams,
                              out, depth + 1))
            return 0;
        cv_u8(out, def->op == IR_ADD ? CV_OP_plus : CV_OP_minus);
        return 1;
    }
    default:
        return 0;
    }
}

/* Both backends turn a TypeKind into the DWARF type tag their debug records
 * carry, so this lives with the rest of the debug plumbing. */
DebugTypeTag ir_type_tag(int type_kind, int is_bool) {
    if (is_bool) return DBG_TY_BOOL;
    switch (type_kind) {
    case TY_VOID: return DBG_TY_VOID;
    case TY_INT: return DBG_TY_INT;
    case TY_FLOAT: return DBG_TY_FLOAT;
    case TY_PTR: return DBG_TY_PTR;
    case TY_ARRAY: return DBG_TY_ARRAY;
    case TY_STRUCT: return DBG_TY_STRUCT;
    default: return DBG_TY_INT;
    }
}

static int *codegen_build_defs(const IRFunction *fn);

typedef struct {
    int active; int early_lbl; int cbr_idx; int cmp_idx; int ret_idx;
    int skip_lo, skip_hi;
    /* Early-return materialization for the pre-prologue stub.
     * ret_kind: 0 = void (just ret), 1 = integer CONST in ret_imm,
     *          -1 = cannot materialize (do not enable gate). */
    int ret_kind;
    int64_t ret_imm;
    int ret_width; /* bytes of the returned CONST, or 0 for void */
    int ret_pre_eax; /* 1: mov/xor eax already emitted before the gate */
} ShrinkWrap;

/* If lbl is an early-exit block that returns void or a single IR_CONST,
 * fill kind/imm/width out-params and return 1.  kind -1 means the block
 * looks like a return but the stub cannot rebuild it. */
static int sw_early_return_info(const IRFunction *fn, int lbl,
                                int *kind, int64_t *imm, int *width) {
    *kind = -1; *imm = 0; *width = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *ins = &fn->insts.data[i];
        if (ins->op != IR_LABEL || (int)ins->imm != lbl) continue;
        size_t j = i + 1;
        int const_idx = -1;
        while (j < fn->insts.len) {
            IROpcode op = fn->insts.data[j].op;
            if (op == IR_DBG_VALUE) { j++; continue; }
            if (op == IR_CONST) {
                if (const_idx >= 0) return 0; /* more than one const */
                const_idx = (int)j;
                j++; continue;
            }
            break;
        }
        if (j >= fn->insts.len || fn->insts.data[j].op != IR_RETURN) return 0;
        const IRInst *ret = &fn->insts.data[j];
        if (ret->a < 0) {
            *kind = 0; /* void */
            return 1;
        }
        if (ret->a >= fn->next_value_id) return 0;
        /* Must be an IR_CONST defined in this block (or uniquely elsewhere). */
        int def = -1;
        if (const_idx >= 0 && fn->insts.data[const_idx].dst == ret->a)
            def = const_idx;
        else {
            for (size_t k = 0; k < fn->insts.len; k++) {
                const IRInst *d = &fn->insts.data[k];
                if (d->dst == ret->a && d->op == IR_CONST) {
                    if (def >= 0) { *kind = -1; return 1; } /* ambiguous */
                    def = (int)k;
                }
            }
        }
        if (def < 0) { *kind = -1; return 1; }
        {
            const IRInst *c = &fn->insts.data[def];
            /* Only GP integer immediates for the stub. */
            if (c->is_float || value_is_float_class(fn, c->dst)
                || value_is_ld(fn, c->dst)) {
                *kind = -1; return 1;
            }
            *kind = 1;
            *imm = c->imm;
            *width = c->width > 0 ? c->width : 4;
            return 1;
        }
    }
    return 0;
}

static ShrinkWrap detect_shrink_wrap(const IRFunction *fn) {
    ShrinkWrap sw; memset(&sw, 0, sizeof sw);
    sw.ret_kind = -1;
    if (!fn || fn->is_naked || fn->is_variadic || fn->has_dyn_alloca) return sw;
    size_t i = 0;
    while (i < fn->insts.len) {
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_PARAM || op == IR_DBG_VALUE || op == IR_LABEL) { i++; continue; }
        break;
    }
    int cmp_idx = -1;
    for (; i < fn->insts.len; i++) {
        const IRInst *ins = &fn->insts.data[i];
        if (ins->op == IR_DBG_VALUE) continue;
        if (ins->op == IR_CONST || ins->op == IR_COPY || ins->op == IR_TRUNC
            || ins->op == IR_ZEXT || ins->op == IR_SEXT) continue;
        if (ins->op == IR_EQ || ins->op == IR_NE || ins->op == IR_LT || ins->op == IR_LE
            || ins->op == IR_GT || ins->op == IR_GE) {
            cmp_idx = (int)i; i++; break;
        }
        return sw;
    }
    if (cmp_idx < 0) return sw;
    while (i < fn->insts.len && fn->insts.data[i].op == IR_DBG_VALUE) i++;
    if (i >= fn->insts.len || fn->insts.data[i].op != IR_CBR) return sw;
    int cbr_idx = (int)i;
    const IRInst *cbr = &fn->insts.data[cbr_idx];
    if (cbr->a != fn->insts.data[cmp_idx].dst) return sw;
    int t_lbl = (int)cbr->imm, f_lbl = cbr->b, early = -1;
    int tk, fk; int64_t ti, fi; int tw, fw;
    int t_ok = sw_early_return_info(fn, t_lbl, &tk, &ti, &tw);
    int f_ok = sw_early_return_info(fn, f_lbl, &fk, &fi, &fw);
    if (t_ok && tk >= 0 && !(f_ok && fk >= 0)) {
        early = t_lbl; sw.ret_kind = tk; sw.ret_imm = ti; sw.ret_width = tw;
    } else if (f_ok && fk >= 0 && !(t_ok && tk >= 0)) {
        early = f_lbl; sw.ret_kind = fk; sw.ret_imm = fi; sw.ret_width = fw;
    } else return sw;
    /* Refuse the gate when the early value cannot be rebuilt in the stub. */
    if (sw.ret_kind < 0) return sw;
    sw.active = 1; sw.early_lbl = early; sw.cbr_idx = cbr_idx; sw.cmp_idx = cmp_idx;
    sw.skip_lo = cmp_idx; sw.skip_hi = cbr_idx;
    return sw;
}

static int emit_shrink_wrap_gate(Buffer *b, const IRFunction *fn, const ShrinkWrap *sw,
                                 const RAResult *ra, size_t *jcc_patch) {
    if (!sw->active || !ra) return 0;
    const IRInst *cmp = &fn->insts.data[sw->cmp_idx];
    const IRInst *cbr = &fn->insts.data[sw->cbr_idx];
    if (cmp->op != IR_EQ && cmp->op != IR_NE) return 0;
    int *defs = codegen_build_defs(fn);
    int imm_side = -1, reg = -1;
    for (int pass = 0; pass < 2; pass++) {
        int v = pass ? cmp->b : cmp->a;
        if (v < 0 || v >= fn->next_value_id || defs[v] < 0) continue;
        const IRInst *d = &fn->insts.data[defs[v]];
        if (d->op == IR_CONST && d->imm == 0) imm_side = v;
        else if (d->op == IR_PARAM) {
            int gp = 0;
            for (size_t k = 0; k < fn->insts.len && (int)k < defs[v]; k++) {
                if (fn->insts.data[k].op != IR_PARAM) continue;
                if (!value_is_float_class(fn, fn->insts.data[k].dst)
                    && !value_is_ld(fn, fn->insts.data[k].dst)) gp++;
            }
            if (gp < 6) {
                static const int sysv_gp[6] = { REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9 };
                reg = sysv_gp[gp];
            }
        } else if (ra->reg[v] >= 0 && ra->reg[v] < 16) reg = ra->reg[v];
    }
    free(defs);
    if (imm_side < 0 || reg < 0) return 0;
    emit_rex_wrb(b, 0, reg, reg); emit_byte(b, 0x85); emit_modrm(b, 3, reg, reg);
    int true_is_early = ((int)cbr->imm == sw->early_lbl);
    int take_eq = true_is_early;
    if (cmp->op == IR_NE) take_eq = !true_is_early;
    emit_byte(b, 0x0F); emit_byte(b, take_eq ? 0x84 : 0x85);
    *jcc_patch = b->len; emit_int32(b, 0);
    return 1;
}

static void emit_epilogue(Buffer *b, int stack_size, const int cs_used[7],
                            int has_dyn_alloca, int omit_fp) {
    if (has_dyn_alloca) {
        int cs_count = (cs_used[0]?1:0) + (cs_used[1]?1:0) + (cs_used[2]?1:0)
                     + (cs_used[3]?1:0) + (cs_used[4]?1:0)
                     + (cs_used[5]?1:0) + (cs_used[6]?1:0);
        int cs_bytes = cs_count * 8;
        if (cs_bytes > 0) {
            /* lea -cs_bytes(%rbp), %rsp: 48 8D 65 (256-cs_bytes) */
            emit_byte(b, 0x48);
            emit_byte(b, 0x8D);
            emit_byte(b, 0x65);
            emit_byte(b, (uint8_t)(-cs_bytes));
        } else {
            /* mov %rbp, %rsp: 48 89 EC */
            emit_byte(b, 0x48);
            emit_byte(b, 0x89);
            emit_byte(b, 0xEC);
        }
    } else if (stack_size != 0) {
        emit_add_rsp_imm32(b, stack_size);
    }
    if (cs_used[6]) emit_pop_r(b, REG_R15);
    if (cs_used[5]) emit_pop_r(b, REG_R14);
    if (cs_used[4]) emit_pop_r(b, REG_RDI);
    if (cs_used[3]) emit_pop_r(b, REG_RSI);
    if (cs_used[2]) emit_pop_r(b, REG_R13);
    if (cs_used[1]) emit_pop_r(b, REG_R12);
    if (cs_used[0]) emit_pop_r(b, REG_RBX);
    if (!omit_fp)
        emit_byte(b, 0x5D);   /* pop %rbp */
    emit_byte(b, 0xC3);   /* ret */
}

/* Def index of each SSA value, or -1. */
static int *codegen_build_defs(const IRFunction *fn) {
    int nv = fn->next_value_id;
    int *def = xmalloc((size_t)(nv > 0 ? nv : 1) * sizeof(int));
    for (int i = 0; i < nv; i++) def[i] = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];
        int d = inst->dst;
        if (d >= 0 && d < nv) def[d] = (int)i;
        if (ir_op_with_overflow(inst->op) && inst->c >= 0 && inst->c < nv)
            def[inst->c] = (int)i;
    }
    return def;
}

/* If `v` is &pinned_alloca or (&pinned_alloca)+const, write rbp offset and
 * return 1.  This is the addressing fold gcc -O0 does for stack slots.
 * Allocas with IR_ALLOCA.imm >= 32 are realigned at IR_ADDR, so a static
 * rbp offset would miss the runtime `and $-align`. */
static int alloca_dyn_align(const IRFunction *fn, const int *def, IRValue slot) {
    if (slot < 0 || slot >= fn->next_value_id || !def || def[slot] < 0) return 0;
    const IRInst *al = &fn->insts.data[def[slot]];
    return al->op == IR_ALLOCA && al->imm >= 32;
}

/* True when incoming param p is stored once into a pinned alloca and will
 * receive a prologue frame home (param_home_off != 0).  Independent of the
 * numeric rbp offset, so it can run before frame layout and shrink the CS
 * save area.  Every IR_ALLOCA with alloca_bytes > 0 and dst >= 0 is later
 * assigned a slot. */
static int param_will_get_frame_home(const IRFunction *fn, const int *ssa_def,
                                     int p, int *out_slot, int *out_field_off,
                                     int *out_store_i) {
    if (!fn || !ssa_def || p < 0 || (size_t)p >= fn->insts.len) return 0;
    const IRInst *pi = &fn->insts.data[p];
    if (pi->op != IR_PARAM) return 0;
    IRValue v = pi->dst;
    if (v < 0 || value_is_ld(fn, v)) return 0;
    if (param_is_mem_blob(pi)) return 0;
    int store_i = -1, nstore = 0, other = 0;
    for (size_t j = 0; j < fn->insts.len; j++) {
        const IRInst *in = &fn->insts.data[j];
        if (in->op == IR_DBG_VALUE || in->op == IR_PARAM ||
            in->op == IR_LABEL || in->op == IR_BR)
            continue;
        if (in->op == IR_STORE_PTR && in->b == v) {
            nstore++;
            store_i = (int)j;
            continue;
        }
        if (in->a == v) { other = 1; break; }
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == v) {
            other = 1;
            break;
        }
        if (in->op == IR_CALL) {
            if (in->call_callee == v) { other = 1; break; }
            for (int k = 0; k < in->call_nargs; k++) {
                if (in->call_args[k] == v) { other = 1; break; }
            }
            if (other) break;
        }
    }
    if (other || nstore != 1 || store_i < 0) return 0;
    const IRInst *st = &fn->insts.data[store_i];
    IRValue ptr = st->a;
    if (ptr < 0 || ptr >= fn->next_value_id || ssa_def[ptr] < 0) return 0;
    int slot = -1, field_off = 0;
    const IRInst *ad = &fn->insts.data[ssa_def[ptr]];
    if (ad->op == IR_ADDR) {
        slot = ad->a;
        field_off = 0;
    } else if (ad->op == IR_ADD) {
        IRValue base_ptr = -1;
        int64_t imm = 0;
        if (ad->a >= 0 && ad->a < fn->next_value_id && ssa_def[ad->a] >= 0
            && ad->b >= 0 && ad->b < fn->next_value_id && ssa_def[ad->b] >= 0) {
            const IRInst *xa = &fn->insts.data[ssa_def[ad->a]];
            const IRInst *xb = &fn->insts.data[ssa_def[ad->b]];
            if (xa->op == IR_ADDR && xb->op == IR_CONST && !xb->is_float) {
                base_ptr = ad->a;
                imm = xb->imm;
            } else if (xb->op == IR_ADDR && xa->op == IR_CONST && !xa->is_float) {
                base_ptr = ad->b;
                imm = xa->imm;
            }
        }
        if (base_ptr < 0 || ssa_def[base_ptr] < 0) return 0;
        const IRInst *ba = &fn->insts.data[ssa_def[base_ptr]];
        if (ba->op != IR_ADDR) return 0;
        slot = ba->a;
        field_off = (int)imm;
    } else {
        return 0;
    }
    if (slot < 0 || slot >= fn->next_value_id || ssa_def[slot] < 0) return 0;
    const IRInst *al = &fn->insts.data[ssa_def[slot]];
    if (al->op != IR_ALLOCA) return 0;
    /* Over-aligned allocas realign at IR_ADDR; the raw slot base is
     * not the address the body stores through (vector32 flakiness). */
    if (alloca_dyn_align(fn, ssa_def, slot)) return 0;
    int store_w = st->width ? st->width : 4;
    int param_w = pi->width ? pi->width : 4;
    if (store_w != param_w) return 0;
    if (field_off < 0 || al->alloca_bytes < field_off + store_w) return 0;
    if (al->alloca_bytes <= 0) return 0;
    /* Only hoist the store into the prologue if it executes unconditionally
     * in the entry block with no intervening memory/control/side-effect ops
     * (other than sibling IR_PARAM spills, which cannot overlap this field).
     * Otherwise hoisting `v.data_.b = val` ahead of `v.data_.i = 0` would
     * reverse store order! */
    for (int k = p + 1; k < store_i; k++) {
        const IRInst *mid = &fn->insts.data[k];
        switch (mid->op) {
        case IR_PARAM:
        case IR_ALLOCA:
        case IR_ADDR:
        case IR_CONST:
        case IR_ADD:
        case IR_DBG_VALUE:
            break;
        case IR_STORE_PTR:
        case IR_STORE:
            if (mid->b >= 0 && mid->b < fn->next_value_id
                && ssa_def[mid->b] >= 0
                && fn->insts.data[ssa_def[mid->b]].op == IR_PARAM
                && mid->a != st->a)
                break;
            return 0;
        default:
            return 0;
        }
    }
    if (out_slot) *out_slot = slot;
    if (out_field_off) *out_field_off = field_off;
    if (out_store_i) *out_store_i = store_i;
    return 1;
}


/* One count per SSA value for the function currently in codegen.
 * Phi elimination emits several IR_COPY with the same dst; ssa_def keeps
 * only the last, so folds must not follow that copy unless it is the only
 * definition.  Filled in after codegen_build_defs, cleared before it is freed. */
static int *g_def_count;
static int g_def_count_n;

static int value_unique_def(const IRFunction *fn, IRValue v);

static void codegen_set_def_count(const IRFunction *fn) {
    int n = fn ? fn->next_value_id : 0;
    free(g_def_count);
    g_def_count = NULL;
    g_def_count_n = 0;
    if (n <= 0) return;
    g_def_count = xmalloc((size_t)n * sizeof(int));
    memset(g_def_count, 0, (size_t)n * sizeof(int));
    g_def_count_n = n;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];
        int d = inst->dst;
        if (d >= 0 && d < n) g_def_count[d]++;
        if (ir_op_with_overflow(inst->op) && inst->c >= 0 && inst->c < n)
            g_def_count[inst->c]++;
    }
}

static void codegen_clear_def_count(void) {
    free(g_def_count);
    g_def_count = NULL;
    g_def_count_n = 0;
}

static int fold_ptr_off(const IRFunction *fn, const int *def, const int *alloca_off,
                        IRValue v, int *out_off, int depth) {
    if (depth > 8 || v < 0 || v >= fn->next_value_id || !def || !alloca_off) return 0;
    int di = def[v];
    if (di < 0) return 0;
    const IRInst *d = &fn->insts.data[di];
    if (d->op == IR_COPY && value_unique_def(fn, v))
        return fold_ptr_off(fn, def, alloca_off, d->a, out_off, depth + 1);
    if (d->op == IR_ADDR && d->a >= 0 && d->a < fn->next_value_id && alloca_off[d->a] != 0) {
        if (alloca_dyn_align(fn, def, d->a)) return 0;
        *out_off = alloca_off[d->a];
        return 1;
    }
    if (d->op == IR_ADD) {
        int base_off = 0;
        if (d->b >= 0 && d->b < fn->next_value_id && def[d->b] >= 0) {
            const IRInst *imm = &fn->insts.data[def[d->b]];
            if (imm->op == IR_CONST && !imm->is_float
                && fold_ptr_off(fn, def, alloca_off, d->a, &base_off, depth + 1)) {
                *out_off = base_off + (int)imm->imm;
                return 1;
            }
        }
        if (d->a >= 0 && d->a < fn->next_value_id && def[d->a] >= 0) {
            const IRInst *imm = &fn->insts.data[def[d->a]];
            if (imm->op == IR_CONST && !imm->is_float
                && fold_ptr_off(fn, def, alloca_off, d->b, &base_off, depth + 1)) {
                *out_off = base_off + (int)imm->imm;
                return 1;
            }
        }
    }
    return 0;
}

/* Alignment recorded on the alloca behind a foldable [rbp+off] pointer.
 * IR_ALLOCA.imm is set only for alignments >= 16. */
static int fold_ptr_alloca_align(const IRFunction *fn, const int *def,
                                 const int *alloca_off, IRValue v, int depth) {
    if (depth > 8 || v < 0 || v >= fn->next_value_id || !fn || !def || !alloca_off)
        return 0;
    int di = def[v];
    if (di < 0) return 0;
    const IRInst *d = &fn->insts.data[di];
    if (d->op == IR_COPY && value_unique_def(fn, v))
        return fold_ptr_alloca_align(fn, def, alloca_off, d->a, depth + 1);
    if (d->op == IR_ADDR && d->a >= 0 && d->a < fn->next_value_id
        && alloca_off[d->a] != 0 && def[d->a] >= 0) {
        const IRInst *al = &fn->insts.data[def[d->a]];
        if (al->op != IR_ALLOCA) return 0;
        return (int)al->imm;
    }
    if (d->op == IR_ADD) {
        if (d->b >= 0 && d->b < fn->next_value_id && def[d->b] >= 0) {
            const IRInst *imm = &fn->insts.data[def[d->b]];
            if (imm->op == IR_CONST && !imm->is_float)
                return fold_ptr_alloca_align(fn, def, alloca_off, d->a, depth + 1);
        }
        if (d->a >= 0 && d->a < fn->next_value_id && def[d->a] >= 0) {
            const IRInst *imm = &fn->insts.data[def[d->a]];
            if (imm->op == IR_CONST && !imm->is_float)
                return fold_ptr_alloca_align(fn, def, alloca_off, d->b, depth + 1);
        }
    }
    return 0;
}

/* movaps/movdqa only when the slot is a 16-aligned alloca and the static
 * offset is a multiple of 16.  Accidental 16-alignment of a weaker slot
 * (char buf[], packed field at +0) is not enough — that would #GP. */
static int frame_off_sse_aligned(const IRFunction *fn, const int *def,
                                 const int *alloca_off, IRValue v, int off) {
    if ((off & 15) != 0) return 0;
    /* Exactly 16: IR_ALLOCA.imm >= 32 is runtime-realigned at IR_ADDR,
     * so a static offset is not the live address. */
    return fold_ptr_alloca_align(fn, def, alloca_off, v, 0) == 16;
}

static int ssa_const_imm(const IRFunction *fn, const int *def, IRValue v, int64_t *imm) {
    if (!fn || !def || v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    if (!value_unique_def(fn, v)) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op != IR_CONST || d->is_float) return 0;
    *imm = d->imm;
    return 1;
}

/* Follow a unique-def COPY / ZEXT / TRUNC chain to a CONST.  O0 lowering
 * often inserts a same-width TRUNC in front of a literal (`b | 1u`). */
static int ssa_const_imm_chain(const IRFunction *fn, const int *def, IRValue v,
                               int64_t *imm) {
    int trunc_w = 0;
    for (int depth = 0; depth < 8; depth++) {
        if (!fn || !def || v < 0 || v >= fn->next_value_id || def[v] < 0)
            return 0;
        if (!value_unique_def(fn, v)) return 0;
        const IRInst *d = &fn->insts.data[def[v]];
        if (d->op == IR_CONST && !d->is_float) {
            int64_t val = d->imm;
            if (trunc_w > 0 && trunc_w < 8) {
                int bits = trunc_w * 8;
                uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1);
                val = (int64_t)((uint64_t)val & mask);
            }
            *imm = val;
            return 1;
        }
        if (d->is_float) return 0;
        if (d->op == IR_COPY && d->a >= 0) {
            v = d->a;
            continue;
        }
        if (d->op == IR_ZEXT && d->a >= 0) {
            v = d->a;
            continue;
        }
        if (d->op == IR_TRUNC && d->a >= 0) {
            if (d->width > 0)
                trunc_w = (trunc_w > 0 && trunc_w < d->width) ? trunc_w : d->width;
            v = d->a;
            continue;
        }
        return 0;
    }
    return 0;
}

/* Mark a sole-use COPY/ZEXT/TRUNC/CONST chain as fused-away immediates.
 * Stop before a value with other uses — a shared CONST (align _Alignof
 * reused in several names) must still be materialized. */
static void skip_const_imm_chain(const IRFunction *fn, const int *ssa_def,
                                 char *fused_skip, char *needed,
                                 const int *raw_uses, int nvals, IRValue v) {
    for (int depth = 0; depth < 8 && v >= 0 && v < nvals; depth++) {
        if (!value_unique_def(fn, v) || ssa_def[v] < 0) return;
        if (raw_uses && raw_uses[v] != 1) return;
        int di = ssa_def[v];
        const IRInst *d = &fn->insts.data[di];
        if (fused_skip) fused_skip[di] = 1;
        if (needed) needed[v] = 0;
        if (d->op == IR_CONST) return;
        if ((d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_TRUNC)
            && d->a >= 0) {
            v = d->a;
            continue;
        }
        return;
    }
}

/* Undo skip_const_imm_chain when a later pass still needs the value in a
 * register (mem-RMW that falls back to or %reg, mem). */
static void unskip_const_imm_chain(const IRFunction *fn, const int *ssa_def,
                                   char *fused_skip, char *needed,
                                   int nvals, IRValue v) {
    for (int depth = 0; depth < 8 && v >= 0 && v < nvals; depth++) {
        if (!value_unique_def(fn, v) || ssa_def[v] < 0) return;
        int di = ssa_def[v];
        const IRInst *d = &fn->insts.data[di];
        if (fused_skip) fused_skip[di] = 0;
        if (needed) needed[v] = 1;
        if (d->op == IR_CONST) return;
        if ((d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_TRUNC)
            && d->a >= 0) {
            v = d->a;
            continue;
        }
        return;
    }
}

/* Constant after COPY/SEXT/ZEXT.  The extension is applied to the source
 * width, so a sign-extended negative index is not treated as its zero-
 * extended bit pattern.  Used only to fold a constant GEP into a displacement;
 * the extension instruction itself is left alone when the index is not a
 * constant. */
static int ssa_extended_const(const IRFunction *fn, const int *def,
                              IRValue v, int64_t *imm) {
    for (int depth = 0; depth < 8; depth++) {
        if (!fn || !def || v < 0 || v >= fn->next_value_id || def[v] < 0)
            return 0;
        if (!value_unique_def(fn, v)) return 0;
        const IRInst *d = &fn->insts.data[def[v]];
        if (d->op == IR_CONST && !d->is_float) {
            *imm = d->imm;
            return 1;
        }
        if (d->op == IR_COPY) {
            v = d->a;
            continue;
        }
        if (d->op != IR_SEXT && d->op != IR_ZEXT) return 0;
        IRValue src = d->a;
        int64_t raw;
        if (!ssa_extended_const(fn, def, src, &raw)) return 0;
        int sw = (fn->value_width && src >= 0 && src < fn->next_value_id)
                 ? fn->value_width[src] : 0;
        /* CONST often has no value_width; IR_ZEXT/SEXT.imm is the src width. */
        if (sw <= 0) sw = (int)d->imm;
        if (sw <= 0 || sw > 8) return 0;
        if (sw >= 8) {
            *imm = raw;
            return 1;
        }
        int bits = sw * 8;
        uint64_t mask = (1ull << bits) - 1;
        uint64_t low = (uint64_t)raw & mask;
        if (d->op == IR_SEXT && (low & (1ull << (bits - 1))))
            low |= ~mask;
        *imm = (int64_t)low;
        return 1;
    }
    return 0;
}

/* Bitwise and/or/xor masks often live as unsigned 32-bit constants
 * (0xffffffe0 for a 5-bit field clear).  Those fail imm_fits_i32 but encode
 * as imm32; a 32-bit ALU op zero-extends into the 64-bit home (gcc -O0). */
static int imm_fits_bitwise_u32(int64_t imm) {
    return (uint64_t)imm <= 0xffffffffu;
}

static int imm_fits_i32(int64_t imm) {
    return imm == (int64_t)(int32_t)imm;
}

/* True if v is a non-address integer offset: peel COPY/SEXT/ZEXT, then
 * reject CONST (those GEPs stay as add+const) and address-producing ops. */
static int isel_ok_index(const IRFunction *fn, const int *def, IRValue v) {
    int depth = 0;
    while (v >= 0 && v < fn->next_value_id && def[v] >= 0 && depth++ < 8) {
        int op = fn->insts.data[def[v]].op;
        if (op == IR_COPY || op == IR_SEXT || op == IR_ZEXT) {
            v = fn->insts.data[def[v]].a;
            continue;
        }
        return op != IR_CONST && op != IR_ADDR && op != IR_GADDR
            && op != IR_GADDR_TLS && op != IR_FADDR;
    }
    return 0;
}

/* ADD of a pinned alloca address and an integer offset → [rbp+off+index]. */
static int fold_rbp_index(const IRFunction *fn, const int *def, const int *alloca_off,
                          IRValue v, int *off, IRValue *index) {
    if (v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op != IR_ADD) return 0;
    int64_t imm;
    int base_off;
    if (!ssa_const_imm(fn, def, d->b, &imm)
        && isel_ok_index(fn, def, d->b)
        && fold_ptr_off(fn, def, alloca_off, d->a, &base_off, 0)) {
        *off = base_off;
        *index = d->b;
        return 1;
    }
    if (!ssa_const_imm(fn, def, d->a, &imm)
        && isel_ok_index(fn, def, d->a)
        && fold_ptr_off(fn, def, alloca_off, d->b, &base_off, 0)) {
        *off = base_off;
        *index = d->a;
        return 1;
    }
    return 0;
}

/* SIB encodable scale: x86 supports *1,*2,*4,*8. */
static int sib_scale_log2(int64_t s) {
    if (s == 1) return 0;
    if (s == 2) return 1;
    if (s == 4) return 2;
    if (s == 8) return 3;
    return -1;
}

/* v's definition is MUL(idx, C) with C a power of two in {1,2,4,8} — the
 * scaled GEP stride emit_pointee_stride produces for p[i].  The MUL result
 * itself is returned as the index (used with SIB scale 1): it is live up to
 * the address ADD right next to the dereference, whereas the MUL's inner
 * operand's register may already have been recycled at that point. */
static int gep_scaled_index(const IRFunction *fn, const int *def, IRValue v,
                            IRValue *idx, int *scale2) {
    if (v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op == IR_SHL) {
        int64_t sh;
        if (ssa_const_imm(fn, def, d->b, &sh) && sh >= 1 && sh <= 3) {
            *scale2 = 0;
            *idx = v;
            return 1;
        }
        return 0;
    }
    if (d->op != IR_MUL) return 0;
    int64_t ca, cb;
    if ((ssa_const_imm(fn, def, d->b, &cb) && sib_scale_log2(cb) >= 0)
        || (ssa_const_imm(fn, def, d->a, &ca) && sib_scale_log2(ca) >= 0)) {
        *scale2 = 0;
        *idx = v;
        return 1;
    }
    return 0;
}

/* Peel COPY to IR_GADDR; return the global name or NULL. */
static const char *peel_gaddr_name(const IRFunction *fn, const int *def,
                                   IRValue v) {
    for (int depth = 0; depth < 4; depth++) {
        if (v < 0 || v >= fn->next_value_id || def[v] < 0) return NULL;
        const IRInst *d = &fn->insts.data[def[v]];
        if (d->op == IR_COPY) {
            v = d->a;
            continue;
        }
        if (d->op == IR_GADDR) return d->call_name;
        return NULL;
    }
    return NULL;
}

/* Phi elimination emits several IR_COPY with the same dst.  ssa_def keeps
 * only the last, so peel_gaddr_name would pick one branch's GADDR for a
 * merge.  Rip-fold only when `v` has a single defining instruction. */
static int value_unique_def(const IRFunction *fn, IRValue v) {
    if (!fn || v < 0 || v >= fn->next_value_id) return 0;
    if (g_def_count && v < g_def_count_n)
        return g_def_count[v] == 1;
    int n = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].dst == v && ++n > 1) return 0;
    }
    return n == 1;
}

/* Rematerialize ADD+imm into dst via lea.  Prefer a live GP home of the
 * non-imm operand; else reload a sole-use frame LOAD and lea (sret i+k
 * after the ADD/LOAD were fused away at the push). */
static int remat_add_imm(Buffer *b, const IRFunction *fn, const int *def,
                         const RAResult *ra, const int *alloca_off,
                         IRValue v, int dst) {
    if (!fn || !def || !ra || v < 0 || v >= fn->next_value_id || def[v] < 0)
        return 0;
    if (!value_unique_def(fn, v)) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op != IR_ADD || d->is_float) return 0;
    int width = d->width > 0 ? d->width : 8;
    int64_t imm = 0;
    IRValue base = -1;
    if (ssa_const_imm(fn, def, d->b, &imm) && imm_fits_i32(imm))
        base = d->a;
    else if (ssa_const_imm(fn, def, d->a, &imm) && imm_fits_i32(imm))
        base = d->b;
    else
        return 0;
    if (base < 0 || base >= fn->next_value_id || def[base] < 0
        || !value_unique_def(fn, base))
        return 0;
    /* Prefer a stable frame slot of i (sret): gp_home may already have been
     * overwritten by earlier stack-arg setup. */
    if (alloca_off) {
        const IRInst *ld = &fn->insts.data[def[base]];
        int off = 0;
        if ((ld->op == IR_LOAD || ld->op == IR_LOAD_PTR)
            && fold_ptr_off(fn, def, alloca_off, ld->a, &off, 0) && off != 0) {
            int lw = ld->width > 0 ? ld->width : width;
            emit_load_disp(b, dst, REG_RBP, off, lw, ld->is_unsigned);
            if (imm == 0) return 1;
            return emit_lea_reg_disp(b, dst, dst, (int32_t)imm, width);
        }
    }
    /* ADD(param, imm): remat lea from the param's GP home.  Safe when the
     * caller materializes stack args before placing reg args, and does not
     * overwrite the param home while rematerializing other ADD(param,*)
     * args (combine_stack 9-arg sink). */
    {
        IRValue bcur = base;
        const IRInst *bd = &fn->insts.data[def[bcur]];
        for (int peel = 0; peel < 4 && bd->op == IR_COPY && bd->a >= 0
             && bd->a < fn->next_value_id && def[bd->a] >= 0
             && value_unique_def(fn, bd->a); peel++) {
            bcur = bd->a;
            bd = &fn->insts.data[def[bcur]];
        }
        if (bd->op == IR_PARAM && !bd->force_stack) {
            int ph = gp_home(ra, bcur);
            if (ph < 0) return 0;
            if (imm == 0) {
                if (dst != ph) emit_mov_rr(b, dst, ph);
                return 1;
            }
            return emit_lea_reg_disp(b, dst, ph, (int32_t)imm, width);
        }
    }
    return 0;
}

/* GP stack-arg materialization: push/store from the value's home when live,
 * else rematerialize ADD+imm into RAX, else reload. */
static int materialize_stack_arg_gp(Buffer *b, const IRFunction *fn,
                                    const int *def, const RAResult *ra,
                                    const int *alloca_off, IRValue v) {
    int h = gp_home(ra, v);
    if (h >= 0) return h;
    if (remat_add_imm(b, fn, def, ra, alloca_off, v, REG_RAX)) return REG_RAX;
    ensure_reg(b, v, REG_RAX, ra);
    return REG_RAX;
}

/* GADDR (or COPY of one) with a unique def — safe for symb(%rip) memops. */

/* True for x86 lock-RMW builtins that can take a local GADDR as symb(%rip). */
static int is_lock_rmw_atomic_call(const IRInst *u) {
    if (!u || u->op != IR_CALL || !u->call_name || u->call_nargs < 1)
        return 0;
    const char *n = u->call_name;
    return strcmp(n, "__fakecc_ldadd") == 0
        || strcmp(n, "__fakecc_ldclr") == 0
        || strcmp(n, "__fakecc_ldeor") == 0
        || strcmp(n, "__fakecc_ldset") == 0
        || strcmp(n, "__fakecc_cas") == 0
        || strcmp(n, "__fakecc_cas_bool") == 0
        || strcmp(n, "__fakecc_cas_old") == 0;
}

static const char *peel_gaddr_name_unique(const IRFunction *fn, const int *def,
                                          IRValue v) {
    if (!value_unique_def(fn, v)) return NULL;
    IRValue cur = v;
    for (int depth = 0; depth < 4; depth++) {
        if (cur < 0 || cur >= fn->next_value_id || def[cur] < 0) return NULL;
        if (!value_unique_def(fn, cur)) return NULL;
        const IRInst *d = &fn->insts.data[def[cur]];
        if (d->op == IR_COPY) {
            cur = d->a;
            continue;
        }
        if (d->op == IR_GADDR) return d->call_name;
        return NULL;
    }
    return NULL;
}


static const char *peel_gaddr_tls_name_unique(const IRFunction *fn, const int *def,
                                              IRValue v) {
    if (!value_unique_def(fn, v)) return NULL;
    IRValue cur = v;
    for (int depth = 0; depth < 4; depth++) {
        if (cur < 0 || cur >= fn->next_value_id || def[cur] < 0) return NULL;
        if (!value_unique_def(fn, cur)) return NULL;
        const IRInst *d = &fn->insts.data[def[cur]];
        if (d->op == IR_COPY) { cur = d->a; continue; }
        if (d->op == IR_GADDR_TLS) return d->call_name;
        return NULL;
    }
    return NULL;
}

/* True when Local-Exec %fs:tpoff folds are allowed for this TLS symbol. */
static int tls_le_ok(EmitModule *out, const char *name, int *gsym_out) {
    if (!g_tls_local_exec || !name) return 0;
    if (target_current()->os == TOS_WINDOWS) return 0;
    if (target_current()->objfmt != TARGET_OBJFMT_ELF) return 0;
    int gsym = emit_module_find_symbol(out, name);
    if (gsym < 0) return 0;
    if (out->syms[gsym].shndx != SECT_TDATA
        && out->syms[gsym].shndx != SECT_TBSS)
        return 0;
    if (gsym_out) *gsym_out = gsym;
    return 1;
}

/* Local non-TLS global defined in this TU — safe for R_X86_64_32S on ELF
 * small-code-model hosts.  PE ImageBase is 0x140000000, so a 32-bit absolute
 * cannot encode the VA; keep RIP-relative on Windows. */
static int gaddr_is_local_abs(const IRModule *ir, const char *name) {
    if (!ir || !name) return 0;
    if (target_current()->objfmt == TARGET_OBJFMT_PE)
        return 0;
    for (size_t i = 0; i < ir->globals.len; i++) {
        const IRGlobal *g = &ir->globals.data[i];
        if (g->name && strcmp(g->name, name) == 0)
            return !g->is_tls;
    }
    return 0;
}

/* Pointer-like base for an unscaled GEP ADD(base, index). */
static int looks_like_addr_base(const IRFunction *fn, const int *def,
                                const int *alloca_off, IRValue v) {
    int depth = 0;
    while (v >= 0 && v < fn->next_value_id && depth++ < 8) {
        if (def[v] < 0) return 1; /* param / unpinned */
        if (!value_unique_def(fn, v)) return 1; /* loop pointer phi */
        const IRInst *d = &fn->insts.data[def[v]];
        int op = d->op;
        if (op == IR_COPY) {
            v = d->a;
            continue;
        }
        if (op == IR_GADDR || op == IR_ADDR || op == IR_GADDR_TLS
            || op == IR_FADDR || op == IR_ADD)
            return 1;
        int off = 0;
        if (fold_ptr_off(fn, def, alloca_off, v, &off, 0)) return 1;
        if (op == IR_LOAD_PTR || op == IR_LOAD || op == IR_CALL
            || op == IR_PARAM)
            return 1;
        return 0;
    }
    return 0;
}

/* Decompose the address feeding a LOAD_PTR/STORE_PTR into
 *     base + index * 2^scale2 + disp
 * where the index*scale term comes from a MUL(idx, 1|2|4|8) GEP stride.
 * The base is any pointer SSA (param, loaded pointer, GADDR, call result…);
 * const-only struct GEPs accumulate in disp.  A fully constant index folds
 * into disp and comes back with *idx_out == -1 (plain [base+disp]).
 *
 * Register liveness rule (the caller only guarantees the dereference sits
 * directly after v's ADD): a register reached by peeling constants is safe
 * to reference only while the peeled ADDs occupy CONSECUTIVE IR positions
 * back from v, so no intervening instruction can have recycled its home.
 * A pinned alloca address ([rbp+off]) is a frame value and stays safe
 * regardless of position. */
/* True when every instruction in (lo, hi) is IR_CONST or IR_DBG_VALUE.
 * emit_add_const inserts a CONST immediately before the ADD; that gap is
 * still safe for fold_gep because the CONST does not clobber the pointer
 * SSA.  Debug markers emit no code and are not uses, so they do not
 * recycle the register either — ignoring them keeps -g from splitting a
 * GEP that folds without -g. */
static int gep_const_only_gap(const IRFunction *fn, int lo, int hi) {
    int k;
    if (lo < 0 || hi < 0 || lo >= hi) return lo == hi;
    for (k = lo + 1; k < hi; k++) {
        IROpcode op = fn->insts.data[k].op;
        if (op != IR_CONST && op != IR_DBG_VALUE)
            return 0;
    }
    return 1;
}

static int peel_sib_scale(const IRFunction *fn, const int *def, IRValue idx,
                          IRValue *inner, int *scale2);

static int fold_gep(const IRFunction *fn, const int *def,
                    const int *alloca_off, IRValue v,
                    IRValue *base_out, IRValue *idx_out, int *scale2_out,
                    int *disp_out) {
    if (v < 0 || v >= fn->next_value_id || !def) return 0;
    IRValue cur = v;
    int disp = 0;
    int expect = def[v];
    for (int depth = 0; depth < 8; depth++) {
        if (cur < 0 || cur >= fn->next_value_id || def[cur] < 0) return 0;
        int cp = def[cur];
        /* Allow CONST-only gaps (emit_add_const); reject anything else. */
        if (cp != expect && !gep_const_only_gap(fn, cp, expect)) {
            int tmp_off = 0;
            if (disp != 0 && imm_fits_i32(disp)
                && !fold_ptr_off(fn, def, alloca_off, cur, &tmp_off, 0)
                && looks_like_addr_base(fn, def, alloca_off, cur)) {
                *base_out = cur;
                *idx_out = -1;
                *scale2_out = 0;
                *disp_out = disp;
                return 1;
            }
            return 0;
        }
        const IRInst *d = &fn->insts.data[cp];
        if (d->op != IR_ADD) {
            /* Const GEPs peeled to a register / GADDR / load base:
             *   ADD(ADD(p, 4), 4) → [p+8].  Without this, PARAM/LOAD
             *   bases fall out of the loop and never become AF_SIB, so
             *   O0 emits lea/add + load instead of mov 8(%reg). */
            if (disp == 0) return 0;
            if (d->op == IR_CONST || d->op == IR_MUL) return 0;
            if (!looks_like_addr_base(fn, def, alloca_off, cur)) return 0;
            if (!imm_fits_i32(disp)) return 0;
            *base_out = cur;
            *idx_out = -1;
            *scale2_out = 0;
            *disp_out = disp;
            return 1;
        }
        IRValue raw_idx = -1, other = -1;
        int sc = -1;
        if (gep_scaled_index(fn, def, d->a, &raw_idx, &sc))
            other = d->b;
        else if (gep_scaled_index(fn, def, d->b, &raw_idx, &sc))
            other = d->a;
        if (raw_idx >= 0) {
            int bdisp = 0;
            IRValue base = other;
            int is_frame = 0;
            int boff = 0;
            if (base >= 0 && base < fn->next_value_id && def[base] >= 0
                && fn->insts.data[def[base]].op == IR_ADD) {
                /* Peel ADD(base, const) layers, demanding consecutive
                 * positions; a non-consecutive layer is usable only when it
                 * resolves to a pinned frame address. */
                int bexpect = cp - 1;
                for (;;) {
                    if (base < 0 || base >= fn->next_value_id
                        || def[base] < 0)
                        return 0;
                    int bp = def[base];
                    const IRInst *bd = &fn->insts.data[bp];
                    if (bd->op != IR_ADD) break;
                    if (bp != bexpect && !gep_const_only_gap(fn, bp, bexpect)) {
                        if (fold_ptr_off(fn, def, alloca_off, base,
                                         &boff, 0)) {
                            is_frame = 1;
                            break;
                        }
                        /* Non-consecutive ptr+const (e.g. h+4 computed
                         * before a non-trivial index) is still a live
                         * register base of this ADD.  Failing the whole
                         * fold forced lea/shl/add + load for p->arr[i]. */
                        break;
                    }
                    int64_t bc;
                    if (ssa_const_imm(fn, def, bd->b, &bc)) {
                        base = bd->a;
                    } else if (ssa_const_imm(fn, def, bd->a, &bc)) {
                        base = bd->b;
                    } else {
                        break; /* non-const ADD: usable register base */
                    }
                    bdisp += (int)bc;
                    bexpect = bp - 1;
                }
            }
            if (!is_frame) {
                int off = 0;
                if (base < 0 || base >= fn->next_value_id || def[base] < 0)
                    return 0;
                if (fold_ptr_off(fn, def, alloca_off, base, &off, 0)) {
                    is_frame = 1;
                    boff = off;
                }
            }
            int64_t total = (int64_t)disp + bdisp + boff;
            IRValue idx = raw_idx;
            int64_t ci;
            if (ssa_const_imm(fn, def, raw_idx, &ci)) {
                total += ci << sc;
                idx = -1;
            } else if (def[raw_idx] >= 0) {
                const IRInst *md = &fn->insts.data[def[raw_idx]];
                int64_t iv = 0, factor = 0;
                int ok = 0;
                if (md->op == IR_MUL
                    && ssa_const_imm(fn, def, md->b, &factor)
                    && ssa_extended_const(fn, def, md->a, &iv))
                    ok = 1;
                else if (md->op == IR_MUL
                         && ssa_const_imm(fn, def, md->a, &factor)
                         && ssa_extended_const(fn, def, md->b, &iv))
                    ok = 1;
                if (ok && factor > 0
                    && iv <= INT64_MAX / factor && iv >= INT64_MIN / factor) {
                    total += iv * factor;
                    idx = -1;
                }
            }
            if (!imm_fits_i32(total)) return 0;
            /* Register bases must be real pointer values, not constants or
             * other scaled indices (plain integer arithmetic stays
             * unfolded). */
            if (!is_frame) {
                int bop = fn->insts.data[def[base]].op;
                if (bop == IR_CONST || bop == IR_MUL) return 0;
            }
            /* Prefer symb(,%idx,scale) over computing MUL/SHL then
             * symb(%reg): peel the stride multiply (and ZEXT/SEXT/COPY) the
             * same way match_lea_local_gep does for LEA. */
            {
                IRValue peeled = idx;
                int psc = 0;
                if (idx >= 0 && peel_sib_scale(fn, def, idx, &peeled, &psc)) {
                    idx = peeled;
                    sc = psc;
                }
            }
            *base_out = is_frame ? -1 : base;
            *idx_out = idx;
            *scale2_out = sc;
            *disp_out = (int)total;
            return 1;
        }
        int64_t c;
        IRValue inner;
        if (ssa_const_imm(fn, def, d->b, &c))
            inner = d->a;
        else if (ssa_const_imm(fn, def, d->a, &c))
            inner = d->b;
        else {
            /* Unscaled GEP: ADD(base, index) with no element stride MUL. */
            IRValue idx_v = -1, base_v = -1;
            if (isel_ok_index(fn, def, d->a)
                && looks_like_addr_base(fn, def, alloca_off, d->b)) {
                idx_v = d->a;
                base_v = d->b;
            } else if (isel_ok_index(fn, def, d->b)
                       && looks_like_addr_base(fn, def, alloca_off, d->a)) {
                idx_v = d->b;
                base_v = d->a;
            } else {
                return 0;
            }
            int is_frame = 0, boff = 0;
            if (fold_ptr_off(fn, def, alloca_off, base_v, &boff, 0))
                is_frame = 1;
            int64_t total = (int64_t)disp + boff;
            IRValue idx = idx_v;
            int64_t ci;
            if (ssa_extended_const(fn, def, idx_v, &ci)) {
                total += ci;
                idx = -1;
            }
            if (!imm_fits_i32(total)) return 0;
            if (!is_frame) {
                if (base_v < 0 || base_v >= fn->next_value_id
                    || def[base_v] < 0)
                    return 0;
                int bop = fn->insts.data[def[base_v]].op;
                if (bop == IR_CONST || bop == IR_MUL) return 0;
            }
            *base_out = is_frame ? -1 : base_v;
            *idx_out = idx;
            *scale2_out = 0;
            *disp_out = (int)total;
            return 1;
        }
        int off = 0;
        if (inner >= 0 && inner < fn->next_value_id
            && fold_ptr_off(fn, def, alloca_off, inner, &off, 0)) {
            /* Pinned frame base reached through one last const ADD: emit
             * plain [rbp+off+disp+c] with no index. */
            int64_t total = (int64_t)disp + c + off;
            if (!imm_fits_i32(total)) return 0;
            *base_out = -1;
            *idx_out = -1;
            *scale2_out = 0;
            *disp_out = (int)total;
            return 1;
        }
        if (inner < 0 || inner >= fn->next_value_id || def[inner] < 0)
            return 0;
        /* CONST between pointer and ADD(ptr, imm) is emit_add_const; keep
         * walking.  Any other gap risks a recycled register. */
        if (def[inner] != cp - 1
            && !gep_const_only_gap(fn, def[inner], cp - 1)) {
            int64_t total = (int64_t)disp + c;
            int tmp_off = 0;
            if (total != 0 && imm_fits_i32(total)
                && !fold_ptr_off(fn, def, alloca_off, inner, &tmp_off, 0)
                && looks_like_addr_base(fn, def, alloca_off, inner)) {
                *base_out = inner;
                *idx_out = -1;
                *scale2_out = 0;
                *disp_out = (int)total;
                return 1;
            }
            return 0;
        }
        disp += (int)c;
        cur = inner;
        expect = def[inner];
    }
    return 0;
}

enum { AF_NONE = 0, AF_RBP_IDX = 1, AF_SIB = 2 };

/* If idx is MUL(simple_index, 1|2|4|8), peel to the inner index and real
 * SIB scale.  "Simple" means LOAD / LOAD_PTR / PARAM through COPY/SEXT/ZEXT
 * only — not ADD/MUL (so i*N+k stays as a byte-offset MUL). */
static int peel_sib_scale(const IRFunction *fn, const int *def, IRValue idx,
                          IRValue *inner, int *scale2) {
    if (idx < 0 || idx >= fn->next_value_id || def[idx] < 0) return 0;
    const IRInst *d = &fn->insts.data[def[idx]];
    int64_t ca, cb;
    int sc;
    IRValue cand = -1;
    if (d->op == IR_SHL) {
        if (ssa_const_imm(fn, def, d->b, &cb) && cb >= 1 && cb <= 3) {
            sc = (int)cb;
            cand = d->a;
        } else {
            return 0;
        }
    } else if (d->op == IR_MUL) {
        if (ssa_const_imm(fn, def, d->b, &cb) && (sc = sib_scale_log2(cb)) >= 0)
            cand = d->a;
        else if (ssa_const_imm(fn, def, d->a, &ca) && (sc = sib_scale_log2(ca)) >= 0)
            cand = d->b;
        else
            return 0;
    } else {
        return 0;
    }
    IRValue v = cand;
    for (int depth = 0; depth < 8 && v >= 0 && v < fn->next_value_id
         && def[v] >= 0; depth++) {
        /* Multi-def values (e.g. mem2reg loop induction phis) form COPY/ADD
         * cycles and are always ordinary GP integer registers — accept them
         * immediately instead of spinning around the cycle to depth == 8. */
        if (!value_unique_def(fn, v)) {
            *inner = cand;
            *scale2 = sc;
            return 1;
        }
        const IRInst *x = &fn->insts.data[def[v]];
        int64_t imm;
        if (x->op == IR_COPY || x->op == IR_SEXT || x->op == IR_ZEXT) {
            v = x->a;
            continue;
        }
        /* x±k stays a usable index (row[i-1] → (%base,%idx,scale)). */
        if ((x->op == IR_ADD || x->op == IR_SUB)
            && (ssa_const_imm(fn, def, x->b, &imm)
                || (x->op == IR_ADD && ssa_const_imm(fn, def, x->a, &imm)))) {
            if (ssa_const_imm(fn, def, x->b, &imm))
                v = x->a;
            else
                v = x->b;
            continue;
        }
        if (x->op == IR_LOAD || x->op == IR_LOAD_PTR || x->op == IR_PARAM) {
            *inner = cand;
            *scale2 = sc;
            return 1;
        }
        /* Masked indexes (table[i & 7]) and other GP ALU results are valid
         * SIB indexes.  Only refuse address producers / calls. */
        if (x->op == IR_GADDR || x->op == IR_GADDR_TLS || x->op == IR_ADDR
            || x->op == IR_FADDR || x->op == IR_CALL || x->op == IR_ALLOCA)
            return 0;
        *inner = cand;
        *scale2 = sc;
        return 1;
    }
    if (v >= 0 && v < fn->next_value_id && def[v] < 0) {
        *inner = cand;
        *scale2 = sc;
        return 1;
    }
    return 0;
}

/* Classify a dereferenced address for -O0 addressing-mode folding.
 *   AF_RBP_IDX: [rbp + idx*2^scale2 + disp]  (idx may be -1)
 *   AF_SIB:     [base + idx*2^scale2 + disp] (idx may be -1)
 * Only called after the plain [rbp+disp] fold_ptr_off case failed and for
 * ordinary 1/2/4/8-byte GP accesses. */


/* Prefer disp(%ptr) over symb(,%idx,scale)+disp when an intermediate
 * pointer from the address GEP still has a GP home.  addr_fold_extras
 * already keeps those intermediates live at folded memops, so the home
 * still holds base+index*scale (or a field pointer) without consulting
 * the spill-forward table cleared at labels. */
static int af_live_ptr_disp(const IRFunction *fn, const int *def,
                            const RAResult *ra, IRValue addr,
                            IRValue *ptr_out, int *disp_out) {
    if (!g_codegen_o1_mode || !fn || !def || !ra || addr < 0) return 0;
    if (addr >= fn->next_value_id) return 0;
    /* Peel field-offset ADD(ptr, imm).  Those ADDs are often fused into the
     * memop and never written — do not trust their RA homes.  The remaining
     * element pointer (base+index*scale) is only safe when its defining
     * instruction was actually emitted (caller checks fused_skip/skip_body). */
    IRValue cur = addr;
    int disp = 0;
    for (int depth = 0; depth < 8; depth++) {
        if (cur < 0 || cur >= fn->next_value_id || def[cur] < 0) break;
        if (!value_unique_def(fn, cur)) break;
        const IRInst *d = &fn->insts.data[def[cur]];
        if (d->op != IR_ADD || d->is_float) break;
        int64_t c = 0;
        IRValue inner = -1;
        if (ssa_const_imm(fn, def, d->b, &c))
            inner = d->a;
        else if (ssa_const_imm(fn, def, d->a, &c))
            inner = d->b;
        else
            break;
        if (!imm_fits_i32((int64_t)disp + c)) break;
        disp += (int)c;
        cur = inner;
    }
    int h = gp_home(ra, cur);
    if (h < 0 || h == REG_RSP || h == REG_RBP) return 0;
    *ptr_out = cur;
    *disp_out = disp;
    return 1;
}

/* Prefer the SSA home for an AF_SIB base so mov 8(%rdi) wins over
 * mov %rdi,%rax; mov 8(%rax).  Avoid RSP and the SIB index reg. */
static int af_sib_base_reg(Buffer *b, IRValue af_base, int idx_r,
                           const RAResult *ra) {
    int base_r = gp_home(ra, af_base);
    if (base_r < 0 || base_r == REG_RSP)
        base_r = REG_RAX;
    if (idx_r >= 0 && idx_r == base_r)
        base_r = (base_r == REG_RAX) ? REG_RCX : REG_RAX;
    ensure_reg(b, af_base, base_r, ra);
    return base_r;
}

static int classify_ptr_addr(const IRFunction *fn, const int *def,
                             const int *alloca_off, IRValue v,
                             IRValue *base_out, IRValue *idx_out,
                             int *scale2_out, int *disp_out) {
    IRValue base = -1, idx = -1;
    int sc = 0, disp = 0;
    if (fold_gep(fn, def, alloca_off, v, &base, &idx, &sc, &disp)) {
        if (base < 0) {
            *base_out = -1;
            *idx_out = idx;
            *scale2_out = sc;
            *disp_out = disp;
            return AF_RBP_IDX;
        }
        *base_out = base;
        *idx_out = idx;
        *scale2_out = sc;
        *disp_out = disp;
        return AF_SIB;
    }
    int off = 0;
    IRValue iv = -1;
    if (fold_rbp_index(fn, def, alloca_off, v, &off, &iv)) {
        *base_out = -1;
        *idx_out = iv;
        *scale2_out = 0;
        *disp_out = off;
        return AF_RBP_IDX;
    }
    return AF_NONE;
}

/* Pure [base + disp] (no index): safe to fold non-adjacently and across
 * multiple memops when both ptr and base have unique SSA definitions
 * (addr_fold_extras extends base's live range to every dereference). */
static int af_disp_only_ok(const IRFunction *fn, const int *def,
                           IRValue ptr, IRValue base, IRValue idx) {
    if (!g_codegen_o1_mode) return 0;
    if (idx >= 0 || base < 0 || ptr < 0) return 0;
    if (ptr >= fn->next_value_id || base >= fn->next_value_id) return 0;
    if (!def || def[ptr] < 0) return 0;
    if (!value_unique_def(fn, ptr) || !value_unique_def(fn, base)) return 0;
    return 1;
}

/* Operand of inst can be encoded as an immediate (gcc -O0 does this). */
static int alu_folds_imm(const IRInst *inst, int which, const IRFunction *fn,
                         const int *def) {
    IRValue v = which ? inst->b : inst->a;
    int64_t imm;
    int ok = (inst->op == IR_BAND || inst->op == IR_BOR || inst->op == IR_BXOR
              || inst->op == IR_SHL || inst->op == IR_SHR || inst->op == IR_ROL)
             ? ssa_const_imm_chain(fn, def, v, &imm)
             : ssa_const_imm(fn, def, v, &imm);
    if (!ok) return 0;
    switch (inst->op) {
    case IR_BAND:
    case IR_BOR:
    case IR_BXOR:
        return imm_fits_i32(imm) || imm_fits_bitwise_u32(imm);
    case IR_ADD:
    case IR_MUL:
        return imm_fits_i32(imm);
    case IR_SUB:
        return which == 1 && imm_fits_i32(imm);
    case IR_SHL:
    case IR_SHR:
    case IR_ROL:
        return which == 1 && imm >= 0 && imm < 64;
    case IR_EQ:
    case IR_NE:
    case IR_LT:
    case IR_LE:
    case IR_GT:
    case IR_GE:
        return which == 1 && imm_fits_i32(imm);
    case IR_DIV:
    case IR_MOD:
        if (which != 1 || inst->is_float) return 0;
        if (!inst->is_unsigned && (inst->width == 4 || inst->width == 8)
            && imm >= 2 && imm <= 0x40000000LL
            && (((uint64_t)imm & ((uint64_t)imm - 1)) == 0))
            return 1;
        if (inst->width == 4 && imm >= 3 && imm <= 0x7fffffffLL
            && (((uint64_t)imm & ((uint64_t)imm - 1)) != 0))
            return 1;
        return 0;
    default:
        return 0;
    }
}

static void mark_reg(char *needed, int *uses, int nv, IRValue v) {
    if (v >= 0 && v < nv) {
        needed[v] = 1;
        uses[v]++;
    }
}

static int match_lea_local_gep(const IRModule *ir, const IRFunction *fn,
                               const int *def, const IRInst *add,
                               IRValue *idx_out, int *scale2_out,
                               const char **name_out);

/* Keep an address-index expression rooted when the address ADD itself was
 * dropped from uses_left (SIB fold).  Walks ADD/MUL/COPY/extend so i*N+k
 * stays live even though the outer byte-offset MUL is the only mark root. */
static void mark_live_index(char *needed, int *uses, int nv,
                            const IRModule *ir, const IRFunction *fn,
                            const int *def, IRValue v, int depth) {
    if (depth > 12 || v < 0 || v >= nv) return;
    mark_reg(needed, uses, nv, v);
    if (def[v] < 0) return;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op == IR_COPY || d->op == IR_SEXT || d->op == IR_ZEXT) {
        mark_live_index(needed, uses, nv, ir, fn, def, d->a, depth + 1);
        return;
    }
    if (d->op == IR_ADD) {
        IRValue li = -1;
        int lsc = 0;
        const char *ln = NULL;
        if (match_lea_local_gep(ir, fn, def, d, &li, &lsc, &ln)) {
            if (li >= 0)
                mark_live_index(needed, uses, nv, ir, fn, def, li, depth + 1);
            return;
        }
    }
    if (d->op == IR_ADD || d->op == IR_MUL || d->op == IR_SUB) {
        mark_live_index(needed, uses, nv, ir, fn, def, d->a, depth + 1);
        mark_live_index(needed, uses, nv, ir, fn, def, d->b, depth + 1);
    }
}

/* Granlund-Montgomery 32-bit signed constant division magic multiplier. */
static int compute_sdiv32_magic(int32_t d, uint32_t *mag_out, int *s_out) {
    if (d < 3) return 0;
    uint32_t ad = (uint32_t)d;
    if ((ad & (ad - 1)) == 0) return 0;
    uint32_t two31 = 0x80000000u;
    uint32_t anc = two31 - 1u - (two31 % ad);
    int p = 31;
    uint32_t q1 = two31 / anc, r1 = two31 - q1 * anc;
    uint32_t q2 = two31 / ad,  r2 = two31 - q2 * ad;
    uint32_t delta;
    do {
        p++;
        q1 = 2u * q1; r1 = 2u * r1;
        if (r1 >= anc) { q1++; r1 -= anc; }
        q2 = 2u * q2; r2 = 2u * r2;
        if (r2 >= ad) { q2++; r2 -= ad; }
        delta = ad - r2;
    } while (p < 63 && (q1 < delta || (q1 == delta && r1 == 0)));
    if (p < 32 || p > 63) return 0;
    *mag_out = q2 + 1u;
    *s_out = p - 32;
    return 1;
}

/* Granlund-Montgomery 32-bit unsigned constant division magic multiplier. */
static int compute_udiv32_magic(uint32_t d, uint32_t *mag_out, int *s_out,
                                int *add_out) {
    if (d < 3 || (d & (d - 1)) == 0) return 0;
    uint32_t nc = ((uint32_t)-1) - (((uint32_t)-d) % d);
    int p = 31;
    uint32_t q1 = 0x80000000u / nc, r1 = 0x80000000u - q1 * nc;
    uint32_t q2 = 0x7fffffffu / d,  r2 = 0x7fffffffu - q2 * d;
    uint32_t delta;
    int add = 0;
    do {
        p++;
        if (r1 >= nc - r1) { q1 = 2u * q1 + 1u; r1 = 2u * r1 - nc; }
        else               { q1 = 2u * q1;      r1 = 2u * r1; }
        if (r2 + 1u >= d - r2) {
            if (q2 >= 0x7fffffffu) add = 1;
            q2 = 2u * q2 + 1u;
            r2 = 2u * r2 + 1u - d;
        } else {
            if (q2 >= 0x80000000u) add = 1;
            q2 = 2u * q2;
            r2 = 2u * r2 + 1u;
        }
        delta = d - 1u - r2;
    } while (p < 64 && (q1 < delta || (q1 == delta && r1 == 0)));
    int s = p - 32;
    if (add && (s < 1 || s > 32)) return 0;
    if (!add && (s < 0 || s > 31)) return 0;
    *mag_out = q2 + 1u;
    *s_out = s;
    *add_out = add;
    return 1;
}

/* ADD(local_gaddr, index_or_scaled) → lea dst, symb(,%idx,scale).
 * Shared GEPs (bitfield RMW) keep a live pointer; folding the ADD into lea
 * removes the lea/imul/add materialization while both load and store still
 * share the resulting register. */
static int match_lea_local_gep(const IRModule *ir, const IRFunction *fn,
                               const int *def, const IRInst *add,
                               IRValue *idx_out, int *scale2_out,
                               const char **name_out) {
    if (!ir || !add || add->op != IR_ADD) return 0;
    IRValue base = -1, idx = -1;
    int sc = 0;
    if (gep_scaled_index(fn, def, add->a, &idx, &sc))
        base = add->b;
    else if (gep_scaled_index(fn, def, add->b, &idx, &sc))
        base = add->a;
    else if (isel_ok_index(fn, def, add->a)
             && peel_gaddr_name(fn, def, add->b)) {
        base = add->b;
        idx = add->a;
        sc = 0;
    } else if (isel_ok_index(fn, def, add->b)
               && peel_gaddr_name(fn, def, add->a)) {
        base = add->a;
        idx = add->b;
        sc = 0;
    } else {
        return 0;
    }
    const char *gn = peel_gaddr_name(fn, def, base);
    if (!gn || !gaddr_is_local_abs(ir, gn)) return 0;
    IRValue inner = idx;
    int psc = 0;
    if (peel_sib_scale(fn, def, idx, &inner, &psc)) {
        *idx_out = inner;
        *scale2_out = psc;
    } else {
        *idx_out = idx;
        *scale2_out = sc;
    }
    *name_out = gn;
    return 1;
}

static void mark_inst_uses_needed(const IRInst *inst, char *needed,
                                int *uses, int nv) {
    if (inst->op == IR_LABEL || inst->op == IR_BR || inst->op == IR_DBG_VALUE) return;
    if (inst->op == IR_ADDR) return; /* alloca id in `a` is not an SSA value use */
    mark_reg(needed, uses, nv, inst->a);
    if (inst->op != IR_CBR && inst->op != IR_CALL && inst->op != IR_ASM)
        mark_reg(needed, uses, nv, inst->b);
    if (inst->op == IR_SELECT)
        mark_reg(needed, uses, nv, inst->c);
    if (inst->op == IR_CALL || inst->op == IR_ASM) {
        if (inst->op == IR_CALL && inst->call_callee >= 0)
            mark_reg(needed, uses, nv, inst->call_callee);
        for (int k = 0; k < inst->call_nargs; k++)
            mark_reg(needed, uses, nv, inst->call_args[k]);
    }
}

/* va_start/va_arg/va_end on a local va_list: fields are addressed as
 * [rbp+disp], so &ap need not stay live (matches gcc -O0). */
static int mark_va_builtin(const IRFunction *fn, const int *def,
                           const int *alloca_off, const IRInst *inst,
                           char *needed, int *uses, int nv) {
    if (!inst->call_name) return 0;
    int is_start = strcmp(inst->call_name, "va_start") == 0;
    int is_arg = strcmp(inst->call_name, "va_arg") == 0;
    int is_end = strcmp(inst->call_name, "va_end") == 0;
    if (!is_start && !is_arg && !is_end) return 0;
    int ap_off = 0;
    if (inst->call_nargs >= 1
        && fold_ptr_off(fn, def, alloca_off, inst->call_args[0], &ap_off, 0)
        && ap_off != 0) {
        if (is_arg) {
            for (int k = 1; k < inst->call_nargs; k++)
                mark_reg(needed, uses, nv, inst->call_args[k]);
        }
        return 1;
    }
    return 0;
}

/* Mark the SSA operands one instruction actually requires at -O0, taking
 * addressing-mode folds into account (a folded dereference needs base/index,
 * not the intermediate address/Gep value). */
static int pure_addr_op(int op) {
    /* COPY stays rooted: mem2reg pointer selects are copies and must still
     * be emitted when their result is live. */
    return op == IR_ADD || op == IR_MUL || op == IR_SEXT || op == IR_ZEXT;
}

/* COPY of ADDR/GADDR whose result is only consumed by folded [rbp+disp]
 * loads/stores (compound-literal field init).  uses_left[dst]==0 at the
 * call site means every use folded.  Do not match a debug-tracked pointer
 * (`T *p = &v` under -g): skipping the lea broke DWARF `print *p`. */
static int is_foldable_addr_copy(const IRFunction *fn, const int *def,
                                const IRInst *u) {
    if (!u || u->op != IR_COPY || u->dst < 0 || u->dst >= fn->next_value_id
        || u->a < 0 || u->a >= fn->next_value_id)
        return 0;
    if (!value_unique_def(fn, u->dst))
        return 0;
    IRValue cur = u->a;
    for (int depth = 0; depth < 4 && cur >= 0 && cur < fn->next_value_id;
         depth++) {
        if (def[cur] < 0) return 0;
        const IRInst *d = &fn->insts.data[def[cur]];
        if (d->op == IR_ADDR || d->op == IR_GADDR || d->op == IR_GADDR_TLS)
            return 1;
        if (d->op == IR_COPY) { cur = d->a; continue; }
        return 0;
    }
    return 0;
}

/* IR_CALL.a is the INTEGER-register sret destination (&agg).  When it folds
 * to [rbp+off], RAX/RDX are stored via disp — no lea of &agg (sret). */
static int call_integer_sret_folds(const IRFunction *fn, const int *def,
                                   const int *alloca_off, const IRInst *inst) {
    if (!inst || inst->op != IR_CALL || inst->x87_pair) return 0;
    if (inst->dst >= 0 || inst->a < 0) return 0;
    if (inst->imm < 1 || inst->imm > 2) return 0;
    int off = 0;
    return fold_ptr_off(fn, def, alloca_off, inst->a, &off, 0) && off != 0;
}

/* Local-abs GEPs rematerialize into R_X86_64_32S, so load+store of the same
 * address (bitfield RMW) can both fold even when the ADD has multiple uses
 * and is not adjacent to every memop.  Other GEPs still need adjacent
 * sole-use so a[i++] keeps a live pointer across i++. */
static int local_abs_af(const IRModule *ir, const IRFunction *fn,
                        const int *def, const int *alloca_off, IRValue v,
                        IRValue *base_out, IRValue *idx_out, int *sc_out,
                        int *disp_out) {
    IRValue base = -1, idx = -1;
    int sc = 0, disp = 0;
    if (classify_ptr_addr(fn, def, alloca_off, v, &base, &idx, &sc, &disp)
        != AF_SIB)
        return 0;
    {
        const char *gn = peel_gaddr_name(fn, def, base);
        if (!(gn && gaddr_is_local_abs(ir, gn))) return 0;
    }
    if (base_out) *base_out = base;
    if (idx_out) *idx_out = idx;
    if (sc_out) *sc_out = sc;
    if (disp_out) *disp_out = disp;
    return 1;
}

/* clear_prime emits two GEPs (load + store) of bits[i>>3]; the SAR indices
 * are distinct SSA values of the same frame load.  Treat them as equivalent
 * when they peel to the same shape. */
static int abs32_idx_equiv(const IRFunction *fn, const int *def,
                           const int *alloca_off, IRValue a, IRValue b,
                           int depth) {
    if (a == b) return 1;
    if (depth > 8 || !fn || !def) return 0;
    if (a < 0 || b < 0 || a >= fn->next_value_id || b >= fn->next_value_id)
        return 0;
    if (def[a] < 0 || def[b] < 0) return 0;
    if (!value_unique_def(fn, a) || !value_unique_def(fn, b)) return 0;
    const IRInst *da = &fn->insts.data[def[a]];
    const IRInst *db = &fn->insts.data[def[b]];
    /* Peel COPY / widen. */
    if (da->op == IR_COPY || da->op == IR_SEXT || da->op == IR_ZEXT
        || da->op == IR_TRUNC)
        return abs32_idx_equiv(fn, def, alloca_off, da->a, b, depth + 1);
    if (db->op == IR_COPY || db->op == IR_SEXT || db->op == IR_ZEXT
        || db->op == IR_TRUNC)
        return abs32_idx_equiv(fn, def, alloca_off, a, db->a, depth + 1);
    if (da->op == IR_SHR && db->op == IR_SHR
        && da->is_unsigned == db->is_unsigned) {
        int64_t ia = 0, ib = 0;
        if (!ssa_const_imm(fn, def, da->b, &ia)
            || !ssa_const_imm(fn, def, db->b, &ib) || ia != ib)
            return 0;
        return abs32_idx_equiv(fn, def, alloca_off, da->a, db->a, depth + 1);
    }
    if ((da->op == IR_LOAD || da->op == IR_LOAD_PTR)
        && (db->op == IR_LOAD || db->op == IR_LOAD_PTR)) {
        int oa = 0, ob = 0;
        if (fold_ptr_off(fn, def, alloca_off, da->a, &oa, 0)
            && fold_ptr_off(fn, def, alloca_off, db->a, &ob, 0)
            && oa != 0 && oa == ob)
            return 1;
    }
    return 0;
}



/* fused_skip a private (raw_uses==1) integer tree that remat_rmw_operand can
 * rebuild.  Only for indexed abs32 RMW (clear_prime): frame RMW like
 * i+=p uses ensure_reg, not remat — skipping its operand LOAD drops the
 * reload after clear_prime.  Does not clear needed[]. */
static void fused_skip_remat_tree(char *fused_skip, const IRFunction *fn,
                                  const int *def, const int *raw_uses,
                                  int nvals, const int *alloca_off,
                                  IRValue v, int depth) {
    if (depth > 12 || !fused_skip || !fn || !def || !raw_uses) return;
    if (v < 0 || v >= nvals || raw_uses[v] != 1) return;
    if (!value_unique_def(fn, v) || def[v] < 0) return;
    int di = def[v];
    if (fused_skip[di]) return;
    const IRInst *d = &fn->insts.data[di];
    switch (d->op) {
    case IR_CONST:
        if (!d->is_float) fused_skip[di] = 1;
        return;
    case IR_COPY:
    case IR_ZEXT:
    case IR_SEXT:
    case IR_TRUNC:
    case IR_BNOT:
    case IR_NEG:
        fused_skip[di] = 1;
        fused_skip_remat_tree(fused_skip, fn, def, raw_uses, nvals, alloca_off,
                              d->a, depth + 1);
        return;
    case IR_SHL:
    case IR_SHR:
    case IR_BAND:
    case IR_BOR:
    case IR_BXOR:
    case IR_ADD:
    case IR_SUB:
        if (d->is_float) return;
        fused_skip[di] = 1;
        fused_skip_remat_tree(fused_skip, fn, def, raw_uses, nvals, alloca_off,
                              d->a, depth + 1);
        fused_skip_remat_tree(fused_skip, fn, def, raw_uses, nvals, alloca_off,
                              d->b, depth + 1);
        return;
    case IR_LOAD:
    case IR_LOAD_PTR: {
        /* Volatile loads must execute; remat trees cannot elide them. */
        if (d->is_volatile) return;
        int off = 0;
        if (!fold_ptr_off(fn, def, alloca_off, d->a, &off, 0) || off == 0)
            return;
        fused_skip[di] = 1;
        if (d->a >= 0 && d->a < nvals && raw_uses[d->a] == 1 && def[d->a] >= 0)
            fused_skip[def[d->a]] = 1;
        return;
    }
    default:
        return;
    }
}

/* Rematerialize a small integer tree into dst.  Used for indexed abs32 RMW
 * masks (~(1<<(i&7))): RA may have reused the mask's home after the fused
 * BAND, so ensure_reg would read a stale register. */
static int remat_rmw_operand(Buffer *b, const IRFunction *fn, const int *def,
                             const RAResult *ra, const int *alloca_off,
                             IRValue v, int dst, int depth) {
    if (depth > 10 || !fn || !def || v < 0 || v >= fn->next_value_id)
        return 0;
    /* Phi / loop-carried i has multiple defs; still copy a live home. */
    if (def[v] < 0 || !value_unique_def(fn, v)) {
        int home = gp_home(ra, v);
        if (home >= 0) {
            if (b && home != dst)
                emit_mov_rr(b, dst, home);
            return 1;
        }
        return 0;
    }
    const IRInst *d = &fn->insts.data[def[v]];
    int width = d->width > 0 ? d->width : 4;
    if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
        || d->op == IR_TRUNC)
        return remat_rmw_operand(b, fn, def, ra, alloca_off, d->a, dst,
                                 depth + 1);
    if (d->op == IR_CONST && !d->is_float) {
        if (b) {
            if (d->imm == 0)
                emit_xor_rr(b, dst);
            else if (imm_fits_i32(d->imm))
                emit_mov_imm32(b, dst, (int32_t)d->imm);
            else
                emit_mov_imm64(b, dst, d->imm);
        }
        return 1;
    }
    if (d->op == IR_LOAD || d->op == IR_LOAD_PTR) {
        int off = 0;
        if (!fold_ptr_off(fn, def, alloca_off, d->a, &off, 0) || off == 0)
            return 0;
        int lw = d->width > 0 ? d->width : width;
        if (b) emit_load_disp(b, dst, REG_RBP, off, lw, d->is_unsigned);
        return 1;
    }
    if (d->op == IR_BNOT) {
        if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->a, dst, depth + 1))
            return 0;
        if (b) emit_unary_f7_w(b, 2, dst, width); /* not */
        return 1;
    }
    if (d->op == IR_NEG) {
        if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->a, dst, depth + 1))
            return 0;
        if (b) emit_unary_f7_w(b, 3, dst, width);
        return 1;
    }
    {
        int64_t imm = 0;
        IRValue base = -1;
        if (ssa_const_imm(fn, def, d->b, &imm))
            base = d->a;
        else if (d->op != IR_SUB && d->op != IR_SHL && d->op != IR_SHR
                 && d->op != IR_ROL && ssa_const_imm(fn, def, d->a, &imm))
            base = d->b;
        if (base >= 0 && (d->op == IR_BAND || d->op == IR_BOR || d->op == IR_BXOR
                          || d->op == IR_ADD)
            && (imm_fits_i32(imm) || ((d->op == IR_BAND || d->op == IR_BOR
                                       || d->op == IR_BXOR)
                                      && imm_fits_bitwise_u32(imm)))) {
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, base, dst,
                                   depth + 1))
                return 0;
            int ext = 0;
            if (d->op == IR_BAND) ext = 4;
            else if (d->op == IR_BOR) ext = 1;
            else if (d->op == IR_BXOR) ext = 6;
            /* ADD ext 0 */
            int ew = width;
            int32_t enc = (int32_t)imm;
            if ((d->op == IR_BAND || d->op == IR_BOR || d->op == IR_BXOR)
                && !imm_fits_i32(imm) && imm_fits_bitwise_u32(imm)) {
                ew = 4;
                enc = (int32_t)(uint32_t)imm;
            }
            if (b) emit_arith_imm_w(b, ext, dst, enc, ew);
            return 1;
        }
        if (base >= 0 && d->op == IR_MUL && !d->is_float && imm_fits_i32(imm)) {
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, base, dst,
                                   depth + 1))
                return 0;
            if (imm == 1)
                return 1;
            if (imm == 2 || imm == 4 || imm == 8) {
                uint8_t sh = (uint8_t)(imm == 2 ? 1 : imm == 4 ? 2 : 3);
                if (b) emit_shift_imm_w(b, 4, dst, sh, width);
                return 1;
            }
            if (imm == 0) {
                if (b) emit_xor_rr(b, dst);
                return 1;
            }
            if (b) emit_imul_imm_w(b, dst, (int32_t)imm, width);
            return 1;
        }
        if (base >= 0 && d->op == IR_SHL && imm >= 0 && imm < 64) {
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, base, dst,
                                   depth + 1))
                return 0;
            if (b) emit_shift_imm_w(b, 4, dst, (uint8_t)imm, width);
            return 1;
        }
        if (base >= 0 && d->op == IR_SHR && imm >= 0 && imm < 64) {
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, base, dst,
                                   depth + 1))
                return 0;
            /* ext 5 = shr, 7 = sar */
            if (b)
                emit_shift_imm_w(b, d->is_unsigned ? 5 : 7, dst, (uint8_t)imm,
                                 width);
            return 1;
        }
        /* Variable shift count: remat count into RCX, base into dst. */
        if (d->op == IR_SHL) {
            if (dst == REG_RCX) return 0;
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->b, REG_RCX,
                                   depth + 1))
                return 0;
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->a, dst,
                                   depth + 1))
                return 0;
            if (b) emit_shift_cl_w(b, 4, dst, width);
            return 1;
        }
        if ((d->op == IR_ADD || d->op == IR_SUB || d->op == IR_BAND
             || d->op == IR_BOR || d->op == IR_BXOR) && !d->is_float) {
            /* i*N+j: remat both sides (N is usually a SHL-imm).  Scratch
             * must not be dst; RDX is free while rematting an index into
             * RSI before the RMW operand is materialized. */
            int scratch = (dst == REG_RDX) ? REG_RCX : REG_RDX;
            if (scratch == dst) return 0;
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->a, dst,
                                   depth + 1))
                return 0;
            if (!remat_rmw_operand(b, fn, def, ra, alloca_off, d->b, scratch,
                                   depth + 1))
                return 0;
            if (b) {
                uint8_t op = 0x01;
                if (d->op == IR_SUB) op = 0x29;
                else if (d->op == IR_BAND) op = 0x21;
                else if (d->op == IR_BOR) op = 0x09;
                else if (d->op == IR_BXOR) op = 0x31;
                emit_arith_rr_w(b, op, dst, scratch, width);
            }
            return 1;
        }
    }
    /* SSA-promoted leaf (parameter i): copy a live home.  Do not trust
     * the home of a computed ALU — RA may have reused it before the
     * RMW store (mul i,4 in ESI, then j+1 overwrites ESI). */
    if (d->op == IR_ADD || d->op == IR_SUB || d->op == IR_MUL
        || d->op == IR_SHL || d->op == IR_SHR || d->op == IR_BAND
        || d->op == IR_BOR || d->op == IR_BXOR || d->op == IR_BNOT
        || d->op == IR_NEG)
        return 0;
    {
        int home = gp_home(ra, v);
        if (home >= 0) {
            if (b && home != dst)
                emit_mov_rr(b, dst, home);
            return 1;
        }
    }
    return 0;
}

/* Dry-run: 1 if remat_rmw_operand can rebuild v without emitting. */
static int can_remat_rmw_operand(const IRFunction *fn, const int *def,
                                 const RAResult *ra, const int *alloca_off,
                                 IRValue v) {
    return remat_rmw_operand(NULL, fn, def, ra, alloca_off, v, REG_RAX, 0);
}

/* Cheap SIB-index remat: a pinned frame LOAD, or a bitwise/shift-imm of
 * one, through COPY/ZEXT/TRUNC (SEXT gets a trailing movsxd).  Used to
 * drop spills of SSA temps such as zext(i&3) when they are only consumed
 * as array indexes.  Does not rematerialize ADD/SUB (those skipped-load
 * trees have been unsafe) and does not reload a named O0 local into a
 * register for reuse as a value — only as a freshly loaded index. */
static void emit_movsxd_rr(Buffer *b, int dst, int src) {
    emit_rex_wrb(b, 1, dst, src);
    emit_byte(b, 0x63);
    emit_modrm(b, 3, dst & 7, src & 7);
}

static int remat_sib_index(Buffer *b, const IRFunction *fn, const int *def,
                           const RAResult *ra, const int *alloca_off,
                           IRValue v, int dst, int depth) {
    int need_sext = 0;
    (void)ra;
    if (depth > 10 || !fn || !def || v < 0 || v >= fn->next_value_id)
        return 0;
    if (def[v] < 0 || !value_unique_def(fn, v))
        return 0;
    /* Peel COPY / ZEXT / TRUNC; remember a SEXT so the 64-bit SIB index
     * sign-extends a 32-bit inner. */
    {
        IRValue cur = v;
        int peel;
        for (peel = 0; peel < 8 && cur >= 0 && cur < fn->next_value_id
             && def[cur] >= 0 && value_unique_def(fn, cur); peel++) {
            const IRInst *p = &fn->insts.data[def[cur]];
            if (p->op == IR_COPY || p->op == IR_ZEXT || p->op == IR_TRUNC) {
                cur = p->a;
                continue;
            }
            if (p->op == IR_SEXT) {
                need_sext = 1;
                cur = p->a;
                continue;
            }
            break;
        }
        v = cur;
    }
    if (v < 0 || v >= fn->next_value_id || def[v] < 0
        || !value_unique_def(fn, v))
        return 0;
    {
        const IRInst *d = &fn->insts.data[def[v]];
        int width = d->width > 0 ? d->width : 4;
        if (d->op == IR_CONST && !d->is_float && imm_fits_i32(d->imm)) {
            if (b) {
                if (d->imm == 0)
                    emit_xor_rr(b, dst);
                else
                    emit_mov_imm32(b, dst, (int32_t)d->imm);
                if (need_sext)
                    emit_movsxd_rr(b, dst, dst);
            }
            return 1;
        }
        if (d->op == IR_LOAD || d->op == IR_LOAD_PTR) {
            int off = 0;
            if (!fold_ptr_off(fn, def, alloca_off, d->a, &off, 0) || off == 0)
                return 0;
            int lw = d->width > 0 ? d->width : width;
            if (b) {
                emit_load_disp(b, dst, REG_RBP, off, lw, d->is_unsigned);
                if (need_sext)
                    emit_movsxd_rr(b, dst, dst);
            }
            return 1;
        }
        {
            int64_t imm = 0;
            IRValue base = -1;
            if (ssa_const_imm(fn, def, d->b, &imm))
                base = d->a;
            else if (d->op != IR_SHL && d->op != IR_SHR && d->op != IR_SUB
                     && d->op != IR_ROL
                     && ssa_const_imm(fn, def, d->a, &imm))
                base = d->b;
            if (base >= 0 && (d->op == IR_BAND || d->op == IR_BOR
                              || d->op == IR_BXOR)
                && (imm_fits_i32(imm)
                    || imm_fits_bitwise_u32(imm))) {
                if (!remat_sib_index(b, fn, def, ra, alloca_off, base, dst,
                                     depth + 1))
                    return 0;
                int ew = width;
                int32_t enc = (int32_t)imm;
                int ext = (d->op == IR_BAND) ? 4 : (d->op == IR_BOR) ? 1 : 6;
                if (!imm_fits_i32(imm) && imm_fits_bitwise_u32(imm)) {
                    ew = 4;
                    enc = (int32_t)(uint32_t)imm;
                }
                if (b) emit_arith_imm_w(b, ext, dst, enc, ew);
                if (b && need_sext)
                    emit_movsxd_rr(b, dst, dst);
                return 1;
            }
            if (base >= 0 && (d->op == IR_SHL || d->op == IR_SHR)
                && imm >= 0 && imm < 64) {
                if (!remat_sib_index(b, fn, def, ra, alloca_off, base, dst,
                                     depth + 1))
                    return 0;
                if (b) {
                    int ext = 4;
                    if (d->op == IR_SHR)
                        ext = d->is_unsigned ? 5 : 7;
                    emit_shift_imm_w(b, ext, dst, (uint8_t)imm, width);
                    if (need_sext)
                        emit_movsxd_rr(b, dst, dst);
                }
                return 1;
            }
        }
    }
    return 0;
}

static int can_remat_sib_index(const IRFunction *fn, const int *def,
                               const RAResult *ra, const int *alloca_off,
                               IRValue v) {
    return remat_sib_index(NULL, fn, def, ra, alloca_off, v, REG_RCX, 0);
}

/* Like remat_sib_index, but a non-const/load leaf may come from a still-live
 * GP home (loop IV).  Used only at test-mem emit after mask setup may have
 * clobbered the folded GEP's temporary home. */
static int remat_testmem_index(Buffer *b, const IRFunction *fn, const int *def,
                               const RAResult *ra, const int *alloca_off,
                               IRValue v, int dst, int depth) {
    int need_sext = 0;
    if (depth > 10 || !fn || !def || !ra || v < 0 || v >= fn->next_value_id)
        return 0;
    if (def[v] < 0 || !value_unique_def(fn, v)) {
        if (b) ensure_reg(b, v, dst, ra);
        return 1;
    }
    {
        IRValue cur = v;
        int peel;
        for (peel = 0; peel < 8 && cur >= 0 && cur < fn->next_value_id
             && def[cur] >= 0 && value_unique_def(fn, cur); peel++) {
            const IRInst *p = &fn->insts.data[def[cur]];
            if (p->op == IR_COPY || p->op == IR_ZEXT || p->op == IR_TRUNC) {
                cur = p->a;
                continue;
            }
            if (p->op == IR_SEXT) {
                need_sext = 1;
                cur = p->a;
                continue;
            }
            break;
        }
        v = cur;
    }
    if (v < 0 || v >= fn->next_value_id) return 0;
    if (def[v] < 0 || !value_unique_def(fn, v)) {
        if (b) {
            ensure_reg(b, v, dst, ra);
            if (need_sext) emit_movsxd_rr(b, dst, dst);
        }
        return 1;
    }
    {
        const IRInst *d = &fn->insts.data[def[v]];
        int width = d->width > 0 ? d->width : 4;
        if (d->op == IR_CONST && !d->is_float && imm_fits_i32(d->imm)) {
            if (b) {
                if (d->imm == 0) emit_xor_rr(b, dst);
                else emit_mov_imm32(b, dst, (int32_t)d->imm);
                if (need_sext) emit_movsxd_rr(b, dst, dst);
            }
            return 1;
        }
        if (d->op == IR_LOAD || d->op == IR_LOAD_PTR) {
            int off = 0;
            if (!fold_ptr_off(fn, def, alloca_off, d->a, &off, 0) || off == 0)
                goto live_leaf;
            if (b) {
                emit_load_disp(b, dst, REG_RBP, off, d->width > 0 ? d->width : width,
                               d->is_unsigned);
                if (need_sext) emit_movsxd_rr(b, dst, dst);
            }
            return 1;
        }
        {
            int64_t imm = 0;
            IRValue base = -1;
            if (ssa_const_imm(fn, def, d->b, &imm))
                base = d->a;
            else if (d->op != IR_SHL && d->op != IR_SHR && d->op != IR_SUB
                     && d->op != IR_ROL
                     && ssa_const_imm(fn, def, d->a, &imm))
                base = d->b;
            if (base >= 0 && (d->op == IR_BAND || d->op == IR_BOR
                              || d->op == IR_BXOR)
                && (imm_fits_i32(imm) || imm_fits_bitwise_u32(imm))) {
                if (!remat_testmem_index(b, fn, def, ra, alloca_off, base, dst,
                                         depth + 1))
                    return 0;
                int ew = width;
                int32_t enc = (int32_t)imm;
                int ext = (d->op == IR_BAND) ? 4 : (d->op == IR_BOR) ? 1 : 6;
                if (!imm_fits_i32(imm) && imm_fits_bitwise_u32(imm)) {
                    ew = 4;
                    enc = (int32_t)(uint32_t)imm;
                }
                if (b) emit_arith_imm_w(b, ext, dst, enc, ew);
                if (b && need_sext) emit_movsxd_rr(b, dst, dst);
                return 1;
            }
            if (base >= 0 && (d->op == IR_SHL || d->op == IR_SHR)
                && imm >= 0 && imm < 64) {
                if (!remat_testmem_index(b, fn, def, ra, alloca_off, base, dst,
                                         depth + 1))
                    return 0;
                if (b) {
                    int ext = 4;
                    if (d->op == IR_SHR)
                        ext = d->is_unsigned ? 5 : 7;
                    emit_shift_imm_w(b, ext, dst, (uint8_t)imm, width);
                    if (need_sext) emit_movsxd_rr(b, dst, dst);
                }
                return 1;
            }
        }
    }
live_leaf:
    if (b) {
        ensure_reg(b, v, dst, ra);
        if (need_sext) emit_movsxd_rr(b, dst, dst);
    }
    return 1;
}

/* Skip sole-use index ops that remat_testmem_index rebuilds at a fused
 * byte-test site.  Stops at live leaves (PARAM / multi-def IV) so the
 * induction variable stays emitted.  Cleared needed[] so a later !needed
 * path cannot revive a home for the skipped SSA. */
static void fused_skip_testmem_index_tree(char *fused_skip, char *needed,
                                         const IRFunction *fn, const int *def,
                                         const int *raw_uses, const char *skip_body,
                                         const RAResult *ra, const int *alloca_off,
                                         int nvals, IRValue v, int depth) {
    if (depth > 12 || !fn || !def || !fused_skip || v < 0 || v >= nvals)
        return;
    if (!raw_uses || raw_uses[v] != 1 || def[v] < 0 || !value_unique_def(fn, v))
        return;
    int di = def[v];
    if ((skip_body && skip_body[di]) || fused_skip[di]) return;
    const IRInst *d = &fn->insts.data[di];
    if (d->op == IR_ALLOCA || d->op == IR_ADDR || d->op == IR_GADDR
        || d->op == IR_GADDR_TLS || d->op == IR_FADDR || d->op == IR_PARAM
        || d->op == IR_LOAD || d->op == IR_LOAD_PTR || d->op == IR_CONST)
        return;
    if (!ra || !remat_testmem_index(NULL, fn, def, ra, alloca_off, v, REG_RCX, 0))
        return;
    if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_TRUNC
        || d->op == IR_SEXT) {
        fused_skip[di] = 1;
        if (needed) needed[v] = 0;
        fused_skip_testmem_index_tree(fused_skip, needed, fn, def, raw_uses,
                                      skip_body, ra, alloca_off, nvals, d->a,
                                      depth + 1);
        return;
    }
    if (d->op == IR_BAND || d->op == IR_BOR || d->op == IR_BXOR
        || d->op == IR_SHL || d->op == IR_SHR) {
        int64_t imm = 0;
        IRValue base = -1;
        if (ssa_const_imm(fn, def, d->b, &imm))
            base = d->a;
        else if (d->op != IR_SHL && d->op != IR_SHR && d->op != IR_SUB
                 && d->op != IR_ROL
                 && ssa_const_imm(fn, def, d->a, &imm))
            base = d->b;
        if (base < 0) return;
        if (d->op == IR_SHL || d->op == IR_SHR) {
            if (imm < 0 || imm >= 64) return;
        } else if (!imm_fits_i32(imm) && !imm_fits_bitwise_u32(imm)) {
            return;
        }
        fused_skip[di] = 1;
        if (needed) needed[v] = 0;
        fused_skip_testmem_index_tree(fused_skip, needed, fn, def, raw_uses,
                                      skip_body, ra, alloca_off, nvals, base,
                                      depth + 1);
        return;
    }
}


/* Rematerialize a byte bit-test mask at the fused test site.
 * Imm-shaped trees use remat_testmem_index.  The sieve/cmov mask
 * `1u << (i & 7)` needs a variable %cl shift; ensure_reg cannot reload
 * it after SELECT arm setup reuses the mask home. */
static int remat_testmem_mask(Buffer *b, const IRFunction *fn, const int *def,
                              const RAResult *ra, const int *alloca_off,
                              IRValue v, int dst) {
    /* Strict imm remat only — remat_testmem_index falls back to ensure_reg
     * of a possibly-stale home, which is exactly what we must avoid. */
    if (remat_sib_index(b, fn, def, ra, alloca_off, v, dst, 0))
        return 1;
    if (!fn || !def || !ra || v < 0 || v >= fn->next_value_id || dst == REG_RCX)
        return 0;
    if (def[v] < 0 || !value_unique_def(fn, v))
        return 0;
    {
        IRValue cur = v;
        int peel;
        for (peel = 0; peel < 6 && cur >= 0 && cur < fn->next_value_id
             && def[cur] >= 0 && value_unique_def(fn, cur); peel++) {
            const IRInst *p = &fn->insts.data[def[cur]];
            if (p->op == IR_COPY || p->op == IR_ZEXT || p->op == IR_TRUNC) {
                cur = p->a;
                continue;
            }
            break;
        }
        v = cur;
    }
    if (v < 0 || v >= fn->next_value_id || def[v] < 0
        || !value_unique_def(fn, v))
        return 0;
    {
        const IRInst *d = &fn->insts.data[def[v]];
        int64_t base_imm = 0;
        IRValue cnt;
        int width;
        if (d->op != IR_SHL) return 0;
        if (!ssa_const_imm(fn, def, d->a, &base_imm) || base_imm != 1)
            return 0;
        cnt = d->b;
        if (cnt < 0) return 0;
        width = d->width > 0 ? d->width : 4;
        if (!b) return 1;
        /* Count is (i&7): remat_sib_index handles BAND with imm; else
         * remat_testmem_index may ensure_reg a live IV into %rcx. */
        if (!remat_sib_index(b, fn, def, ra, alloca_off, cnt, REG_RCX, 0)
            && !remat_testmem_index(b, fn, def, ra, alloca_off, cnt, REG_RCX, 0))
            ensure_reg(b, cnt, REG_RCX, ra);
        emit_mov_imm32(b, dst, 1);
        emit_shift_cl_w(b, 4, dst, width);
        return 1;
    }
}

/* Non-debug instructions strictly between `earlier` and `later`.
 * Zero means the two are adjacent once IR_DBG_VALUE markers are ignored,
 * so -g cannot change a fold that keys off "the def is the previous
 * instruction".  -1 when `earlier` is not before `later`. */
static int cg_real_delta(const IRFunction *fn, int earlier, size_t later) {
    if (!fn || earlier < 0 || (size_t)earlier >= later) return -1;
    int n = 0;
    for (size_t k = (size_t)earlier + 1; k < later; k++)
        if (fn->insts.data[k].op != IR_DBG_VALUE) n++;
    return n;
}

/* True when only DBG/CONST sit between two arith ops — safe for lea fusion
 * because CONST does not clobber GP homes of the lea operands. */
static int cg_lea_gap_ok(const IRFunction *fn, int earlier, size_t later) {
    if (!fn || earlier < 0 || (size_t)earlier >= later) return 0;
    for (size_t k = (size_t)earlier + 1; k < later; k++) {
        IROpcode op = fn->insts.data[k].op;
        if (op == IR_DBG_VALUE || op == IR_CONST) continue;
        return 0;
    }
    return 1;
}

/* If inst is a GP/FP scalar load/store whose address folds the same way
 * isel does, return the peeled SIB index, -2 if the address is a plain
 * [rbp+disp] (no index), or -1 if isel will not fold it. */
static IRValue memop_folded_sib_idx(const IRModule *ir, const IRFunction *fn,
                                    const int *def, const int *alloca_off,
                                    const int *raw_uses, const IRInst *inst,
                                    size_t ii) {
    IRValue ptr = -1, val = -1;
    if (!inst) return -1;
    if (inst->op == IR_LOAD_PTR) {
        ptr = inst->a;
        val = inst->dst;
    } else if (inst->op == IR_STORE_PTR) {
        ptr = inst->a;
        val = inst->b;
    } else
        return -1;
    {
        int off = 0;
        if (fold_ptr_off(fn, def, alloca_off, ptr, &off, 0))
            return -2;
    }
    {
        int fp_scalar = value_is_float_class(fn, val)
                        && (inst->width == 4 || inst->width == 8);
        int gp_scalar = !value_is_float_class(fn, val)
                        && !value_is_ld(fn, val)
                        && (inst->width == 1 || inst->width == 2
                            || inst->width == 4 || inst->width == 8);
        if (!(fp_scalar || gp_scalar))
            return -1;
    }
    {
        IRValue af_base = -1, af_idx = -1;
        int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
        int af_sole = ptr < 0 || !raw_uses || raw_uses[ptr] <= 1;
        int af_adj = ptr >= 0 && ptr < fn->next_value_id
                     && def[ptr] >= 0
                     && cg_real_delta(fn, def[ptr], ii) == 0
                     && af_sole;
        if (local_abs_af(ir, fn, def, alloca_off, ptr,
                         &af_base, &af_idx, &af_sc, &af_disp))
            af_kind = AF_SIB;
        else {
            int k = classify_ptr_addr(fn, def, alloca_off, ptr,
                                      &af_base, &af_idx, &af_sc, &af_disp);
            if (k == AF_RBP_IDX
                || (k != AF_NONE
                    && (af_adj || af_disp_only_ok(fn, def, ptr, af_base, af_idx))))
                af_kind = k;
        }
        if (af_kind == AF_NONE)
            return -1;
        if (af_idx >= 0) {
            IRValue inner = af_idx;
            int psc = 0;
            if (peel_sib_scale(fn, def, af_idx, &inner, &psc))
                af_idx = inner;
        }
        return af_idx; /* may be -1: folded disp-only SIB */
    }
}

static int idx_chain_reaches(const IRFunction *fn, const int *def,
                             IRValue from, IRValue to, int depth) {
    if (from == to) return 1;
    if (depth > 8 || !fn || !def) return 0;
    if (from < 0 || from >= fn->next_value_id || def[from] < 0)
        return 0;
    {
        const IRInst *d = &fn->insts.data[def[from]];
        if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
            || d->op == IR_TRUNC)
            return idx_chain_reaches(fn, def, d->a, to, depth + 1);
    }
    {
        IRValue inner = -1;
        int psc = 0;
        if (peel_sib_scale(fn, def, from, &inner, &psc) && inner != from)
            return idx_chain_reaches(fn, def, inner, to, depth + 1);
    }
    return 0;
}

static int inst_uses_val(const IRInst *u, IRValue v) {
    int k;
    if (!u || v < 0) return 0;
    if (u->op != IR_ADDR && u->a == v) return 1;
    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM && u->b == v)
        return 1;
    if (u->op == IR_CALL || u->op == IR_ASM) {
        if (u->op == IR_CALL && u->call_callee == v) return 1;
        for (k = 0; k < u->call_nargs; k++)
            if (u->call_args[k] == v) return 1;
    } else if (u->op == IR_VNARROW) {
        if (u->c == v || u->d == v) return 1;
        for (k = 0; k < u->call_nargs; k++)
            if (u->call_args[k] == v) return 1;
    }
    return 0;
}

static int value_only_used_as_folded_addr(const IRModule *ir,
                                          const IRFunction *fn, const int *def,
                                          const int *alloca_off,
                                          const int *raw_uses,
                                          const char *skip_body,
                                          IRValue v, char *memo, int depth);

static int value_only_used_as_sib_index(const IRModule *ir,
                                        const IRFunction *fn, const int *def,
                                        const int *alloca_off,
                                        const int *raw_uses,
                                        const char *skip_body,
                                        IRValue v, char *memo_idx,
                                        char *memo_addr, int depth);

static int folded_users_idx_reaches(const IRModule *ir, const IRFunction *fn,
                                    const int *def, const int *alloca_off,
                                    const int *raw_uses, const char *skip_body,
                                    IRValue addr, IRValue idx, int depth) {
    size_t uj;
    if (depth > 12 || !fn || addr < 0) return 0;
    for (uj = 0; uj < fn->insts.len; uj++) {
        const IRInst *u;
        if (skip_body && skip_body[uj]) continue;
        u = &fn->insts.data[uj];
        if (u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR) {
            IRValue ix;
            if (u->a != addr) continue;
            ix = memop_folded_sib_idx(ir, fn, def, alloca_off,
                                      raw_uses, u, uj);
            if (ix >= 0 && idx_chain_reaches(fn, def, ix, idx, 0))
                return 1;
        } else if (u->op == IR_ADD && u->dst >= 0
                   && (u->a == addr || u->b == addr)) {
            /* GEP is typically ADD(base, MUL(idx, scale)) — the scaled
             * index is operand b. */
            if (folded_users_idx_reaches(ir, fn, def, alloca_off, raw_uses,
                                         skip_body, u->dst, idx, depth + 1))
                return 1;
        }
    }
    return 0;
}

static int value_only_used_as_folded_addr(const IRModule *ir,
                                          const IRFunction *fn, const int *def,
                                          const int *alloca_off,
                                          const int *raw_uses,
                                          const char *skip_body,
                                          IRValue v, char *memo, int depth) {
    size_t uj;
    int uses = 0, ok = 0;
    if (depth > 16 || !fn || !def || v < 0 || v >= fn->next_value_id)
        return 0;
    if (memo) {
        if (memo[v] == 1) return 1;
        if (memo[v] == 2) return 0;
    }
    if (!value_unique_def(fn, v)) {
        if (memo) memo[v] = 2;
        return 0;
    }
    for (uj = 0; uj < fn->insts.len; uj++) {
        const IRInst *u;
        if (skip_body && skip_body[uj]) continue;
        u = &fn->insts.data[uj];
        if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
            continue;
        if (!inst_uses_val(u, v)) continue;
        uses++;
        if ((u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR) && u->a == v) {
            IRValue ix = memop_folded_sib_idx(ir, fn, def, alloca_off,
                                              raw_uses, u, uj);
            if (ix != -1) { /* folded, with or without an index */
                ok++;
                continue;
            }
        }
        if (u->op == IR_ADD && u->dst >= 0
            && value_only_used_as_folded_addr(ir, fn, def, alloca_off,
                                              raw_uses, skip_body, u->dst,
                                              memo, depth + 1)) {
            ok++;
            continue;
        }
        if (memo) memo[v] = 2;
        return 0;
    }
    if (uses > 0 && uses == ok) {
        if (memo) memo[v] = 1;
        return 1;
    }
    if (memo) memo[v] = 2;
    return 0;
}

static int alu_imm_of(const IRFunction *fn, const int *def, const IRInst *d,
                      IRValue v) {
    int64_t imm = 0;
    if (!d || d->is_float) return 0;
    if (d->op != IR_BAND && d->op != IR_BOR && d->op != IR_BXOR
        && d->op != IR_SHL && d->op != IR_SHR)
        return 0;
    if (d->a == v && ssa_const_imm(fn, def, d->b, &imm)) return 1;
    if (d->b == v && d->op != IR_SHL && d->op != IR_SHR
        && ssa_const_imm(fn, def, d->a, &imm))
        return 1;
    return 0;
}

static int value_only_used_as_sib_index(const IRModule *ir,
                                        const IRFunction *fn, const int *def,
                                        const int *alloca_off,
                                        const int *raw_uses,
                                        const char *skip_body,
                                        IRValue v, char *memo_idx,
                                        char *memo_addr, int depth) {
    size_t uj;
    int uses = 0, ok = 0;
    if (depth > 16 || !fn || !def || v < 0 || v >= fn->next_value_id)
        return 0;
    if (memo_idx) {
        if (memo_idx[v] == 1) return 1;
        if (memo_idx[v] == 2) return 0;
    }
    if (!value_unique_def(fn, v)) {
        if (memo_idx) memo_idx[v] = 2;
        return 0;
    }
    for (uj = 0; uj < fn->insts.len; uj++) {
        const IRInst *u;
        if (skip_body && skip_body[uj]) continue;
        u = &fn->insts.data[uj];
        if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
            continue;
        if (!inst_uses_val(u, v)) continue;
        uses++;
        /* A store/call/return of the value itself is not an index use,
         * even when the same memop's address also indexes by v. */
        if (u->op == IR_STORE_PTR && u->b == v)
            goto fail;
        if (u->op == IR_STORE && u->b == v)
            goto fail;
        if (u->op == IR_RETURN && u->a == v)
            goto fail;
        if (u->op == IR_CALL || u->op == IR_ASM)
            goto fail;
        if ((u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR) && u->a != v) {
            /* v is used, but not as the pointer and not as the stored
             * value: should not happen for these opcodes. */
            goto fail;
        }
        if ((u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR) && u->a == v) {
            IRValue ix = memop_folded_sib_idx(ir, fn, def, alloca_off,
                                              raw_uses, u, uj);
            if (ix >= 0 && idx_chain_reaches(fn, def, ix, v, 0)) {
                ok++;
                continue;
            }
            goto fail;
        }
        if (u->op == IR_COPY || u->op == IR_ZEXT || u->op == IR_SEXT
            || u->op == IR_TRUNC) {
            if (value_only_used_as_sib_index(ir, fn, def, alloca_off, raw_uses,
                                             skip_body, u->dst, memo_idx,
                                             memo_addr, depth + 1)) {
                ok++;
                continue;
            }
            goto fail;
        }
        if (u->op == IR_MUL || u->op == IR_ADD) {
            if (value_only_used_as_folded_addr(ir, fn, def, alloca_off,
                                               raw_uses, skip_body, u->dst,
                                               memo_addr, depth + 1)
                && folded_users_idx_reaches(ir, fn, def, alloca_off, raw_uses,
                                            skip_body, u->dst, v, 0)) {
                ok++;
                continue;
            }
            goto fail;
        }
        if (alu_imm_of(fn, def, u, v)
            && value_only_used_as_sib_index(ir, fn, def, alloca_off, raw_uses,
                                            skip_body, u->dst, memo_idx,
                                            memo_addr, depth + 1)) {
            ok++;
            continue;
        }
        goto fail;
    }
    if (uses > 0 && uses == ok) {
        if (memo_idx) memo_idx[v] = 1;
        return 1;
    }
fail:
    if (memo_idx) memo_idx[v] = 2;
    return 0;
}

/* Skip a rematable SIB-index tree whose every use is a folded SIB index.
 * Never skips IR_ALLOCA / ADDR (named locals stay in memory). */
static void fused_skip_sib_index_tree(char *fused_skip, const IRModule *ir,
                                      const IRFunction *fn, const int *def,
                                      const int *raw_uses, const char *skip_body,
                                      int nvals, const int *alloca_off,
                                      const RAResult *ra, char *memo_idx,
                                      char *memo_addr, IRValue v, int depth) {
    const IRInst *d;
    int di;
    if (depth > 12 || !fused_skip || !fn || !def || v < 0 || v >= nvals)
        return;
    if (!value_unique_def(fn, v) || def[v] < 0) return;
    di = def[v];
    if (fused_skip[di]) return;
    d = &fn->insts.data[di];
    if (d->op == IR_ALLOCA || d->op == IR_ADDR || d->op == IR_GADDR
        || d->op == IR_GADDR_TLS || d->op == IR_FADDR || d->op == IR_PARAM)
        return;
    if (d->op != IR_CONST
        && !can_remat_sib_index(fn, def, ra, alloca_off, v))
        return;
    if (!value_only_used_as_sib_index(ir, fn, def, alloca_off, raw_uses,
                                      skip_body, v, memo_idx, memo_addr, 0))
        return;
    fused_skip[di] = 1;
    switch (d->op) {
    case IR_CONST:
        return;
    case IR_COPY:
    case IR_ZEXT:
    case IR_SEXT:
    case IR_TRUNC:
        fused_skip_sib_index_tree(fused_skip, ir, fn, def, raw_uses, skip_body,
                                  nvals, alloca_off, ra, memo_idx, memo_addr,
                                  d->a, depth + 1);
        return;
    case IR_BAND:
    case IR_BOR:
    case IR_BXOR:
    case IR_SHL:
    case IR_SHR:
        fused_skip_sib_index_tree(fused_skip, ir, fn, def, raw_uses, skip_body,
                                  nvals, alloca_off, ra, memo_idx, memo_addr,
                                  d->a, depth + 1);
        fused_skip_sib_index_tree(fused_skip, ir, fn, def, raw_uses, skip_body,
                                  nvals, alloca_off, ra, memo_idx, memo_addr,
                                  d->b, depth + 1);
        return;
    case IR_LOAD:
    case IR_LOAD_PTR:
        /* Skip a private reload of the pinned local; never the alloca. */
        if (d->a >= 0 && d->a < nvals && raw_uses && raw_uses[d->a] == 1
            && def[d->a] >= 0) {
            int ai = def[d->a];
            int aop = fn->insts.data[ai].op;
            if (aop != IR_ALLOCA && aop != IR_ADDR && aop != IR_GADDR
                && aop != IR_PARAM)
                fused_skip[ai] = 1;
        }
        return;
    default:
        return;
    }
}


/* SEXT of a sole-use frame LOAD_PTR → one movsx/movsxd from [rbp+off]. */
static int sext_folds_frame_load(const IRFunction *fn, const int *def,
                                 const int *alloca_off, const int *raw_uses,
                                 const IRInst *sext, int *off_out, int *width_out) {
    if (!sext || sext->op != IR_SEXT) return 0;
    int src_w = (int)sext->imm;
    if (src_w != 1 && src_w != 2 && src_w != 4) return 0;
    IRValue a = sext->a;
    if (a < 0 || a >= fn->next_value_id || def[a] < 0) return 0;
    if (raw_uses && raw_uses[a] > 1) return 0;
    const IRInst *ld = &fn->insts.data[def[a]];
    if (ld->op != IR_LOAD_PTR || ld->width != src_w) return 0;
    int off = 0;
    if (!fold_ptr_off(fn, def, alloca_off, ld->a, &off, 0)) return 0;
    if (off_out) *off_out = off;
    if (width_out) *width_out = src_w;
    return 1;
}

/* 1 when this dereference folds away the pointer SSA (uses base/index
 * instead).  Requires adjacent sole-use so shared GEPs (a[i++] load+store)
 * keep the address ADD live — except local-abs GEPs (see local_abs_af). */
static int deref_folds_addr(const IRModule *ir, const IRFunction *fn,
                            const int *def, const int *alloca_off,
                            const int *raw_uses, const IRInst *inst,
                            size_t ii) {
    if (!inst || (inst->op != IR_LOAD_PTR && inst->op != IR_STORE_PTR))
        return 0;
    IRValue v = inst->a;
    int dummy = 0;
    if (fold_ptr_off(fn, def, alloca_off, v, &dummy, 0)) return 1;
    IRValue val = inst->op == IR_LOAD_PTR ? inst->dst : inst->b;
    /* Scalar float/double use the same [rbp+idx*8] fold as GP (nbody). */
    if (value_is_ld(fn, val)) return 0;
    if (value_is_float_class(fn, val)
        && inst->width != 4 && inst->width != 8)
        return 0;
    if (!value_is_float_class(fn, val)
        && inst->width != 1 && inst->width != 2 && inst->width != 4
        && inst->width != 8)
        return 0;
    if (v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    {
        const char *gn = peel_gaddr_name_unique(fn, def, v);
        if (gn && gaddr_is_local_abs(ir, gn)) return 1;
        const char *tgn = peel_gaddr_tls_name_unique(fn, def, v);
        if (tgn && g_tls_local_exec) return 1;
    }
    if (local_abs_af(ir, fn, def, alloca_off, v, NULL, NULL, NULL, NULL))
        return 1;
    IRValue base = -1, idx = -1;
    int sc = 0, disp = 0;
    int kind = classify_ptr_addr(fn, def, alloca_off, v, &base, &idx, &sc,
                                 &disp);
    /* [rbp+idx*s+d] rematerializes from the GEP (gcc -O0 RMW on stack
     * arrays).  Shared load+store of &a[i] may both fold. */
    if (kind == AF_RBP_IDX) return 1;
    if (kind == AF_NONE) return 0;
    if (af_disp_only_ok(fn, def, v, base, idx)) return 1;
    if (raw_uses && raw_uses[v] > 1) return 0;
    return cg_real_delta(fn, def[v], ii) == 0;
}

static void codegen_mark_inst_roots(char *needed, int *uses,
                                    const int *raw_uses, const int *uses_left,
                                    int nv, const IRModule *ir,
                                    const IRFunction *fn,
                                    const int *def, const int *alloca_off,
                                    const IRInst *inst, size_t ii) {
    int dummy;
    if (inst->op == IR_LOAD_PTR) {
            IRValue ab = -1, ai = -1;
            int asc = 0, adisp = 0;
            if (fold_ptr_off(fn, def, alloca_off, inst->a, &dummy, 0))
                return;
            /* symb(%rip) load — do not keep the GADDR lea live. */
            {
                const char *gn = peel_gaddr_name_unique(fn, def, inst->a);
                if (gn && gaddr_is_local_abs(ir, gn)
                    && !value_is_float_class(fn, inst->dst)
                    && !value_is_ld(fn, inst->dst)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8))
                    return;
                const char *tgn = peel_gaddr_tls_name_unique(fn, def, inst->a);
                if (tgn && g_tls_local_exec
                    && !value_is_float_class(fn, inst->dst)
                    && !value_is_ld(fn, inst->dst)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8))
                    return;
            }
            /* Fold a fresh GEP only when the address ADD is immediately
             * before the dereference AND the address value is not used
             * anywhere else: a dereference folded into [base+index*s]
             * relies on base/index registers surviving the materialized
             * ADD; if another instruction (e.g. the matching STORE_PTR
             * of a pre-increment) also uses the address, the ADD is
             * emitted and coalesces with its base register, so folding
             * would read [addr+idx] twice. */
            int adjacent = inst->a >= 0 && inst->a < fn->next_value_id
                           && def[inst->a] >= 0
                           && cg_real_delta(fn, def[inst->a], ii) == 0;
            int sole_use = inst->a < 0 || raw_uses[inst->a] <= 1;
            int af_ok = 0;
            int fp_scalar = value_is_float_class(fn, inst->dst)
                            && (inst->width == 4 || inst->width == 8);
            int gp_scalar = !value_is_float_class(fn, inst->dst)
                            && !value_is_ld(fn, inst->dst)
                            && (inst->width == 1 || inst->width == 2
                                || inst->width == 4 || inst->width == 8);
            if (gp_scalar || fp_scalar) {
                if (local_abs_af(ir, fn, def, alloca_off, inst->a,
                                 &ab, &ai, &asc, &adisp))
                    af_ok = 1;
                else {
                    int k = classify_ptr_addr(fn, def, alloca_off, inst->a,
                                              &ab, &ai, &asc, &adisp);
                    if (k == AF_RBP_IDX
                        || (k != AF_NONE
                            && ((adjacent && sole_use)
                                || af_disp_only_ok(fn, def, inst->a, ab, ai))))
                        af_ok = 1;
                }
            }
            if (af_ok) {
            /* Local GADDR folds into R_X86_64_32S; no lea of the base.
             * A computed base (e.g. &buf[i] for buf[i][k]) must keep its
             * whole address expression live once the cell ADD is folded. */
            if (ab >= 0) {
                const char *gn = peel_gaddr_name(fn, def, ab);
                if (!(gn && gaddr_is_local_abs(ir, gn)))
                    mark_live_index(needed, uses, nv, ir, fn, def, ab, 0);
            }
            if (ai >= 0) {
                IRValue inner = ai;
                int psc = 0;
                if (peel_sib_scale(fn, def, ai, &inner, &psc))
                    mark_live_index(needed, uses, nv, ir, fn, def, inner, 0);
                else
                    mark_live_index(needed, uses, nv, ir, fn, def, ai, 0);
            }
            return;
        }
        mark_reg(needed, uses, nv, inst->a);
        return;
    }
    if (inst->op == IR_STORE_PTR) {
            IRValue ab = -1, ai = -1;
            int asc = 0, adisp = 0;
            if (fold_ptr_off(fn, def, alloca_off, inst->a, &dummy, 0)) {
                mark_reg(needed, uses, nv, inst->b);
                return;
            }
            {
                const char *gn = peel_gaddr_name_unique(fn, def, inst->a);
                if (gn && gaddr_is_local_abs(ir, gn)
                    && !value_is_float_class(fn, inst->b)
                    && !value_is_ld(fn, inst->b)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8)) {
                    mark_reg(needed, uses, nv, inst->b);
                    return;
                }
                const char *tgn = peel_gaddr_tls_name_unique(fn, def, inst->a);
                if (tgn && g_tls_local_exec
                    && !value_is_float_class(fn, inst->b)
                    && !value_is_ld(fn, inst->b)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8)) {
                    mark_reg(needed, uses, nv, inst->b);
                    return;
                }
            }
            int adjacent = inst->a >= 0 && inst->a < fn->next_value_id
                           && def[inst->a] >= 0
                           && cg_real_delta(fn, def[inst->a], ii) == 0;
            int sole_use = inst->a < 0 || raw_uses[inst->a] <= 1;
            int af_ok = 0;
            int fp_scalar = value_is_float_class(fn, inst->b)
                            && (inst->width == 4 || inst->width == 8);
            int gp_scalar = !value_is_float_class(fn, inst->b)
                            && !value_is_ld(fn, inst->b)
                            && (inst->width == 1 || inst->width == 2
                                || inst->width == 4 || inst->width == 8);
            if (gp_scalar || fp_scalar) {
                if (local_abs_af(ir, fn, def, alloca_off, inst->a,
                                 &ab, &ai, &asc, &adisp))
                    af_ok = 1;
                else {
                    int k = classify_ptr_addr(fn, def, alloca_off, inst->a,
                                              &ab, &ai, &asc, &adisp);
                    if (k == AF_RBP_IDX
                        || (k != AF_NONE
                            && ((adjacent && sole_use)
                                || af_disp_only_ok(fn, def, inst->a, ab, ai))))
                        af_ok = 1;
                }
            }
            if (af_ok) {
            if (ab >= 0) {
                const char *gn = peel_gaddr_name(fn, def, ab);
                if (!(gn && gaddr_is_local_abs(ir, gn)))
                    mark_live_index(needed, uses, nv, ir, fn, def, ab, 0);
            }
            if (ai >= 0) {
                IRValue inner = ai;
                int psc = 0;
                if (peel_sib_scale(fn, def, ai, &inner, &psc))
                    mark_live_index(needed, uses, nv, ir, fn, def, inner, 0);
                else
                    mark_live_index(needed, uses, nv, ir, fn, def, ai, 0);
            }
            mark_reg(needed, uses, nv, inst->b);
            return;
        }
        mark_reg(needed, uses, nv, inst->a);
        mark_reg(needed, uses, nv, inst->b);
        return;
    }
    /* A pure address step whose result is only consumed by [rbp+disp] folds
     * must not keep its inputs alive: otherwise the constant-index multiply
     * and the lea of the base are emitted and then ignored by the folded
     * load or store. */
    if (pure_addr_op(inst->op) && inst->dst >= 0 && inst->dst < nv
        && uses_left && uses_left[inst->dst] == 0)
        return;
    if (is_foldable_addr_copy(fn, def, inst) && inst->dst >= 0
        && inst->dst < nv && uses_left && uses_left[inst->dst] == 0)
        return;
    if (inst->op == IR_ADD) {
        IRValue li = -1;
        int lsc = 0;
        const char *ln = NULL;
        if (match_lea_local_gep(ir, fn, def, inst, &li, &lsc, &ln)) {
            if (li >= 0)
                mark_live_index(needed, uses, nv, ir, fn, def, li, 0);
            return;
        }
    }
    if (inst->op == IR_VNARROW) {
        mark_reg(needed, uses, nv, inst->a);
        mark_reg(needed, uses, nv, inst->b);
        mark_reg(needed, uses, nv, inst->c);
        mark_reg(needed, uses, nv, inst->d);
        for (int k = 0; k < inst->call_nargs; k++)
            mark_reg(needed, uses, nv, inst->call_args[k]);
        return;
    }
    if (inst->op == IR_VADD || inst->op == IR_VSUB || inst->op == IR_VMUL
        || inst->op == IR_VDIV || inst->op == IR_VBAND || inst->op == IR_VBOR
        || inst->op == IR_VBXOR) {
        mark_reg(needed, uses, nv, inst->dst);
        mark_reg(needed, uses, nv, inst->a);
        mark_reg(needed, uses, nv, inst->b);
        return;
    }
    if (alu_folds_imm(inst, 1, fn, def)) {
        mark_reg(needed, uses, nv, inst->a);
        return;
    }
    if (alu_folds_imm(inst, 0, fn, def)) {
        mark_reg(needed, uses, nv, inst->b);
        return;
    }
    if (sext_folds_frame_load(fn, def, alloca_off, raw_uses, inst, NULL, NULL))
        return; /* frame load is folded into the SEXT; leave LOAD dead */
    if (inst->op == IR_CALL
        && mark_va_builtin(fn, def, alloca_off, inst, needed, uses, nv))
        return;
    if (call_integer_sret_folds(fn, def, alloca_off, inst)) {
        /* Folded &agg: mark args/callee only, not CALL.a. */
        if (inst->call_callee >= 0)
            mark_reg(needed, uses, nv, inst->call_callee);
        for (int k = 0; k < inst->call_nargs; k++)
            mark_reg(needed, uses, nv, inst->call_args[k]);
        return;
    }
    /* lock RMW/CAS on a local GADDR folds to symb(%rip) — same as a
     * local-abs LOAD_PTR/STORE_PTR, so do not keep the lea live. */
    if (inst->op == IR_CALL && is_lock_rmw_atomic_call(inst)
        && inst->call_args && inst->call_nargs >= 1) {
        const char *gn = peel_gaddr_name_unique(fn, def, inst->call_args[0]);
        if (gn && gaddr_is_local_abs(ir, gn)) {
            if (inst->call_callee >= 0)
                mark_reg(needed, uses, nv, inst->call_callee);
            for (int k = 1; k < inst->call_nargs; k++)
                mark_reg(needed, uses, nv, inst->call_args[k]);
            return;
        }
    }
    mark_inst_uses_needed(inst, needed, uses, nv);
}

/* Values that must materialize in a register (escaped pointers, arithmetic
 * operands, call args).  Every instruction marks the operands it actually
 * requires; LOAD_PTR/STORE_PTR mark base/index instead of the intermediate
 * address SSA when the dereference folds into [base+index*scale+disp].
 *
 * Marking is a plain forward sweep over all instructions rather than a
 * use-def closure: post-mem2reg IR is not strictly SSA — a value id can be
 * defined more than once (loop variables), so def[id] only names the last
 * definition and a closure would drop the operands of the earlier ones. */
static void codegen_mark_needed_and_uses(const IRModule *ir,
                                 const IRFunction *fn, const int *def,
                                 const int *alloca_off, const char *skip_body,
                                 char *needed, int *ssa_uses,
                                 const int *raw_uses, const int *uses_left) {
    int nv = fn->next_value_id > 0 ? fn->next_value_id : 1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (skip_body && skip_body[i]) continue;
        codegen_mark_inst_roots(needed, ssa_uses, raw_uses, uses_left, nv, ir,
                                fn, def, alloca_off, &fn->insts.data[i], i);
    }
}

/* i128 add/sub is `lo ± lo; hi ± hi ± carry`, with the carry materialized
 * by an unsigned compare and an extend.  When that chain is intact, x86
 * keeps the carry in CF and emits adc/sbb.  A zero high half drops the
 * middle add, and the selector emits adc/sbb $0 instead.
 * Returns the index of the final high add, or -1.  *zero_hi is 1 when
 * the other high half is absent. */
static int match_i128_carry(const IRFunction *fn, const int *uses, size_t i,
                            int *is_sub, int *zero_hi) {
    if (!fn || i + 3 >= fn->insts.len) return -1;
    const IRInst *lo = &fn->insts.data[i];
    int sub = lo->op == IR_SUB;
    if ((lo->op != IR_ADD && !sub) || lo->width != 8 || lo->is_float)
        return -1;
    const IRInst *lt = &fn->insts.data[i + 1];
    const IRInst *zx = &fn->insts.data[i + 2];
    if (lt->op != IR_LT || !lt->is_unsigned || lt->dst < 0) return -1;
    if (sub) {
        if (lt->a != lo->a || lt->b != lo->b) return -1;
    } else if (lt->a != lo->dst || lt->b != lo->a) {
        return -1;
    }
    /* coerce() sign-extends the 0/1 carry.  0 and 1 survive either extend. */
    if ((zx->op != IR_ZEXT && zx->op != IR_SEXT) || zx->a != lt->dst || zx->dst < 0)
        return -1;
    if (!uses || lt->dst >= fn->next_value_id || zx->dst >= fn->next_value_id)
        return -1;
    if (uses[lt->dst] != 1 || uses[zx->dst] != 1)
        return -1;
    if (i + 4 < fn->insts.len) {
        const IRInst *mid = &fn->insts.data[i + 3];
        const IRInst *hi = &fn->insts.data[i + 4];
        if (mid->op == lo->op && mid->width == 8 && !mid->is_float && mid->dst >= 0
            && hi->op == lo->op && hi->width == 8 && !hi->is_float && hi->dst >= 0
            && mid->dst < fn->next_value_id && uses[mid->dst] == 1) {
            int hi_ok = sub ? (hi->a == mid->dst && hi->b == zx->dst)
                            : ((hi->a == mid->dst && hi->b == zx->dst)
                               || (hi->a == zx->dst && hi->b == mid->dst));
            if (hi_ok) {
                *is_sub = sub;
                *zero_hi = 0;
                return (int)(i + 4);
            }
        }
    }
    const IRInst *hi = &fn->insts.data[i + 3];
    if (hi->op != lo->op || hi->width != 8 || hi->is_float || hi->dst < 0)
        return -1;
    int zx_a = hi->a == zx->dst;
    int zx_b = hi->b == zx->dst;
    if (zx_a == zx_b) return -1;
    if (sub && !zx_b) return -1;
    *is_sub = sub;
    *zero_hi = 1;
    return (int)(i + 3);
}


/* ---- GNU inline asm (IR_ASM) -------------------------------------- */
/* Constraint letter → hard register (SysV).  -1 = none / needs alloc. */
static int asm_constr_hardreg(const char *c) {
    if (!c) return -1;
    while (*c == '=' || *c == '+' || *c == '&' || *c == '%' || *c == '*') c++;
    /* multi-alternative: take first */
    while (*c) {
        if (*c == 'a') return REG_RAX;
        if (*c == 'b') return REG_RBX;
        if (*c == 'c') return REG_RCX;
        if (*c == 'd') return REG_RDX;
        if (*c == 'S') return REG_RSI;
        if (*c == 'D') return REG_RDI;
        if (*c == ',') { c++; continue; }
        break;
    }
    return -1;
}

static int asm_constr_is_imm(const char *c) {
    if (!c) return 0;
    while (*c == '=' || *c == '+' || *c == '&' || *c == '%') c++;
    while (*c) {
        if (*c == 'i' || *c == 'n' || *c == 'N') return 1;
        if (*c == 'r' || *c == 'm' || *c == 'a' || *c == 'b' || *c == 'c' ||
            *c == 'd' || *c == 'S' || *c == 'D' || *c == 'q' || *c == 'Q' ||
            *c == 'g' || *c == 'X') return 0;
        if (*c == ',') { c++; continue; }
        c++;
    }
    return 0;
}

static int asm_constr_is_mem(const char *c) {
    if (!c) return 0;
    while (*c == '=' || *c == '+' || *c == '&' || *c == '%') c++;
    while (*c) {
        if (*c == 'm' || *c == 'o') return 1;
        if (*c == 'r' || *c == 'a' || *c == 'b' || *c == 'c' || *c == 'd' ||
            *c == 'S' || *c == 'D' || *c == 'i' || *c == 'n' || *c == 'N')
            return 0;
        if (*c == ',') { c++; continue; }
        c++;
    }
    return 0;
}

static int asm_constr_is_rw(const char *c) {
    return c && strchr(c, '+') != NULL;
}


/* Map a GNU asm clobber name to a GP register, or -1 for non-GP (memory/cc). */
static int asm_clobber_reg(const char *name) {
    if (!name || !*name) return -1;
    while (*name == ' ' || *name == '%') name++;
    /* Strip trailing whitespace in-place via local compare. */
    char buf[16];
    size_t n = 0;
    while (name[n] && name[n] != ',' && name[n] != ' ' && n + 1 < sizeof buf) {
        buf[n] = name[n];
        n++;
    }
    buf[n] = 0;
    if (!buf[0]) return -1;
    if (!strcmp(buf, "memory") || !strcmp(buf, "cc")) return -1;
    if (!strcmp(buf, "rax") || !strcmp(buf, "eax") || !strcmp(buf, "ax") || !strcmp(buf, "al")) return REG_RAX;
    if (!strcmp(buf, "rbx") || !strcmp(buf, "ebx") || !strcmp(buf, "bx") || !strcmp(buf, "bl")) return REG_RBX;
    if (!strcmp(buf, "rcx") || !strcmp(buf, "ecx") || !strcmp(buf, "cx") || !strcmp(buf, "cl")) return REG_RCX;
    if (!strcmp(buf, "rdx") || !strcmp(buf, "edx") || !strcmp(buf, "dx") || !strcmp(buf, "dl")) return REG_RDX;
    if (!strcmp(buf, "rsi") || !strcmp(buf, "esi") || !strcmp(buf, "si") || !strcmp(buf, "sil")) return REG_RSI;
    if (!strcmp(buf, "rdi") || !strcmp(buf, "edi") || !strcmp(buf, "di") || !strcmp(buf, "dil")) return REG_RDI;
    if (!strcmp(buf, "rsp") || !strcmp(buf, "esp")) return REG_RSP;
    if (!strcmp(buf, "rbp") || !strcmp(buf, "ebp")) return REG_RBP;
    if (!strcmp(buf, "r8") || !strcmp(buf, "r8d") || !strcmp(buf, "r8b")) return REG_R8;
    if (!strcmp(buf, "r9") || !strcmp(buf, "r9d") || !strcmp(buf, "r9b")) return REG_R9;
    if (!strcmp(buf, "r10") || !strcmp(buf, "r10d") || !strcmp(buf, "r10b")) return REG_R10;
    if (!strcmp(buf, "r11") || !strcmp(buf, "r11d") || !strcmp(buf, "r11b")) return REG_R11;
    if (!strcmp(buf, "r12") || !strcmp(buf, "r12d") || !strcmp(buf, "r12b")) return REG_R12;
    if (!strcmp(buf, "r13") || !strcmp(buf, "r13d") || !strcmp(buf, "r13b")) return REG_R13;
    if (!strcmp(buf, "r14") || !strcmp(buf, "r14d") || !strcmp(buf, "r14b")) return REG_R14;
    if (!strcmp(buf, "r15") || !strcmp(buf, "r15d") || !strcmp(buf, "r15b")) return REG_R15;
    return -1;
}

static int asm_clobber_mask(const char *cl) {
    int mask = 0;
    if (!cl) return 0;
    const char *p = cl;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        int r = asm_clobber_reg(p);
        if (r >= 0) mask |= 1 << r;
        while (*p && *p != ',') p++;
    }
    return mask;
}

static int asm_pick_scratch(int used_mask) {
    static const int cands[] = {
        REG_R10, REG_R11, REG_R8, REG_R9, REG_RSI, REG_RDI, REG_RAX, REG_RCX, REG_RDX
    };
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        int r = cands[i];
        if (!(used_mask & (1 << r))) return r;
    }
    return REG_R11;
}

/* Try to read an IR_CONST immediate for value v; return 1 if found. */
static int asm_try_const(const IRFunction *fn, IRValue v, int64_t *out) {
    if (v < 0) return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *ins = &fn->insts.data[i];
        if (ins->dst == v && ins->op == IR_CONST && !ins->is_float) {
            *out = ins->imm;
            return 1;
        }
    }
    return 0;
}

static void emit_ir_asm(Buffer *text, EmitModule *out, const IRFunction *fn,
                        const IRInst *inst, const RAResult *ra,
                        const int *ssa_def, const int *alloca_off) {
    int n_out = (int)inst->imm;
    int n_in = inst->call_nargs - n_out;
    if (n_out < 0) n_out = 0;
    if (n_in < 0) n_in = 0;
    int nops = n_out + n_in;
    IAsmOperand *ops = calloc((size_t)(nops > 0 ? nops : 1), sizeof(IAsmOperand));
    int *out_addr = calloc((size_t)(n_out > 0 ? n_out : 1), sizeof(int));
    int used = 0;
    int i;
    int clobber_m = asm_clobber_mask(inst->asm_clobbers);

    for (i = 0; i < n_out; i++) out_addr[i] = -1;

    /* Pre-compute hard regs demanded by constraints so out_addr avoids them. */
    int hard_demand = clobber_m;
    for (i = 0; i < nops; i++) {
        const char *c = (inst->asm_constraints && inst->asm_constraints[i])
                            ? inst->asm_constraints[i] : "r";
        int h = asm_constr_hardreg(c);
        if (h >= 0) hard_demand |= 1 << h;
        /* matching-constraint digit handled later for inputs */
        if (asm_constr_is_imm(c) && i >= n_out)
            hard_demand |= 1 << REG_RDX;
    }

    /* ---- Outputs: keep address in a scratch; value lives in hard reg ---- */
    for (i = 0; i < n_out; i++) {
        const char *c = (inst->asm_constraints && inst->asm_constraints[i])
                            ? inst->asm_constraints[i] : "r";
        IRValue v = inst->call_args[i]; /* address of lvalue */
        int w = 8;
        if (inst->call_arg_nbytes && inst->call_arg_nbytes[i] > 0)
            w = inst->call_arg_nbytes[i];
        ops[i].width = w;
        ops[i].sym = NULL;

        int addr_r = asm_pick_scratch(used | hard_demand);
        {
            int frame_off = 0;
            /* Rematerialize &local: -O1 may skip emitting IR_ADDR when the
             * address folds to [rbp+off], leaving ensure_reg reading a stale
             * home. */
            if (ssa_def && alloca_off
                && fold_ptr_off(fn, ssa_def, alloca_off, v, &frame_off, 0)
                && frame_off != 0) {
                emit_lea_rbp(text, addr_r, frame_off);
            } else {
                ensure_reg(text, v, addr_r, ra);
            }
        }
        used |= 1 << addr_r;
        out_addr[i] = addr_r;

        if (asm_constr_is_mem(c)) {
            ops[i].kind = 2;
            ops[i].reg = addr_r;
            continue;
        }
        int hard = asm_constr_hardreg(c);
        if (hard < 0) {
            hard = asm_pick_scratch(used | hard_demand);
            used |= 1 << hard;
        } else {
            used |= 1 << hard;
        }
        if (asm_constr_is_rw(c)) {
            /* load current value into hard from (addr) */
            int ww = ops[i].width;
            if (ww == 1) {
                emit_rex_wrb(text, 0, hard, addr_r);
                emit_byte(text, 0x8A);
                if ((addr_r & 7) == 4) { emit_modrm(text, 0, hard & 7, 4); emit_byte(text, 0x24); }
                else if ((addr_r & 7) == 5) { emit_modrm(text, 1, hard & 7, 5); emit_byte(text, 0); }
                else emit_modrm(text, 0, hard & 7, addr_r & 7);
            } else {
                if (ww == 2) emit_byte(text, 0x66);
                emit_rex_wrb(text, ww == 8 ? 1 : 0, hard, addr_r);
                emit_byte(text, 0x8B);
                if ((addr_r & 7) == 4) { emit_modrm(text, 0, hard & 7, 4); emit_byte(text, 0x24); }
                else if ((addr_r & 7) == 5) { emit_modrm(text, 1, hard & 7, 5); emit_byte(text, 0); }
                else emit_modrm(text, 0, hard & 7, addr_r & 7);
            }
        }
        ops[i].kind = 0;
        ops[i].reg = hard;
    }

    /* ---- Inputs: push from homes (no sibling clobber), then pop to hard ---- */
    {
        int hard_of[16];
        int kind_of[16]; /* 0=reg, 1=imm, 2=mem */
        int64_t imm_of[16];
        int w_of[16];
        int pushed[16];
        for (i = 0; i < 16; i++) {
            hard_of[i] = -1; kind_of[i] = 0; imm_of[i] = 0; w_of[i] = 8; pushed[i] = 0;
        }
        for (i = 0; i < n_in; i++) {
            int oi = n_out + i;
            const char *c = (inst->asm_constraints && inst->asm_constraints[oi])
                                ? inst->asm_constraints[oi] : "r";
            IRValue v = inst->call_args[oi];
            int w = 8;
            if (inst->call_arg_nbytes && inst->call_arg_nbytes[oi] > 0)
                w = inst->call_arg_nbytes[oi];
            w_of[i] = w;

            if (asm_constr_is_imm(c)) {
                int64_t imm = 0;
                if (asm_try_const(fn, v, &imm)) {
                    kind_of[i] = 1;
                    imm_of[i] = imm;
                    continue;
                }
                hard_of[i] = REG_RDX;
                w_of[i] = 2;
            } else if (asm_constr_is_mem(c)) {
                kind_of[i] = 2;
            } else {
                int hard = asm_constr_hardreg(c);
                const char *q = c;
                while (*q == '=' || *q == '+' || *q == '&' || *q == '%') q++;
                if (*q >= '0' && *q <= '9') {
                    int m = *q - '0';
                    if (m >= 0 && m < n_out && ops[m].kind == 0)
                        hard = ops[m].reg;
                }
                if (hard >= 0) {
                    /* Share with matching output hard reg when same letter. */
                    for (int j = 0; j < n_out; j++) {
                        if (ops[j].kind == 0 && ops[j].reg == hard) {
                            hard_of[i] = hard;
                            break;
                        }
                    }
                    if (hard_of[i] < 0) hard_of[i] = hard;
                }
            }
        }

        /* Push inputs right-to-left so pop left-to-right restores order.
         * Prefer rematerializing an IR_CONST into a scratch then push — at
         * -O1 the const's SSA home may never have been written if folds
         * kept it immediate-only. */
        for (i = n_in - 1; i >= 0; i--) {
            if (kind_of[i] == 1) continue; /* imm constraint: no push */
            int oi = n_out + i;
            IRValue v = inst->call_args[oi];
            int64_t cimm = 0;
            int blocked = 0;
            for (int j = 0; j < n_out; j++)
                if (out_addr[j] >= 0) blocked |= 1 << out_addr[j];
            if (asm_try_const(fn, v, &cimm)) {
                int tmp = asm_pick_scratch(blocked | used | hard_demand);
                /* movabs tmp, imm */
                emit_rex_wrb(text, 1, 0, tmp);
                emit_byte(text, (uint8_t)(0xB8 + (tmp & 7)));
                for (int b = 0; b < 8; b++)
                    emit_byte(text, (uint8_t)((cimm >> (8 * b)) & 0xFF));
                emit_push_r(text, tmp);
            } else {
                int home = gp_home(ra, v);
                if (home >= 0) {
                    emit_push_r(text, home);
                } else {
                    int tmp = asm_pick_scratch(blocked);
                    ensure_reg(text, v, tmp, ra);
                    emit_push_r(text, tmp);
                }
            }
            pushed[i] = 1;
        }

        /* Pop into destination regs (hard or fresh scratch for 'r'/'m'). */
        for (i = 0; i < n_in; i++) {
            int oi = n_out + i;
            ops[oi].width = w_of[i];
            ops[oi].sym = NULL;
            if (kind_of[i] == 1) {
                ops[oi].kind = 1;
                ops[oi].imm = imm_of[i];
                continue;
            }
            int dest;
            if (hard_of[i] >= 0) {
                dest = hard_of[i];
            } else {
                int blocked = used | hard_demand;
                for (int j = 0; j < i; j++) {
                    int oj = n_out + j;
                    if (ops[oj].kind == 0 || ops[oj].kind == 2)
                        blocked |= 1 << ops[oj].reg;
                }
                for (int j = 0; j < n_out; j++)
                    if (out_addr[j] >= 0) blocked |= 1 << out_addr[j];
                dest = asm_pick_scratch(blocked);
            }
            if (pushed[i])
                emit_pop_r(text, dest);
            used |= 1 << dest;
            if (kind_of[i] == 2) {
                ops[oi].kind = 2;
                ops[oi].reg = dest;
            } else {
                ops[oi].kind = 0;
                ops[oi].reg = dest;
            }
        }
    }

    /* Save out_addr regs across the template (template/clobbers may smash them). */
    for (i = 0; i < n_out; i++) {
        if (out_addr[i] >= 0)
            emit_push_r(text, out_addr[i]);
    }

    if (iasm_emit_x86(text, out, inst->call_name ? inst->call_name : "",
                      ops, nops, inst->loc.file, inst->loc.line, inst->loc.col) != 0) {
        free(ops);
        free(out_addr);
        return;
    }

    for (i = n_out - 1; i >= 0; i--) {
        if (out_addr[i] >= 0)
            emit_pop_r(text, out_addr[i]);
    }

    /* Store register outputs back through saved addresses. */
    for (i = 0; i < n_out; i++) {
        if (ops[i].kind != 0) continue;
        int addr = out_addr[i];
        int hard = ops[i].reg;
        int w = ops[i].width > 0 ? ops[i].width : 8;
        if (addr < 0) continue;
        if (w == 1) {
            emit_rex_wrb(text, 0, hard, addr);
            emit_byte(text, 0x88);
            if ((addr & 7) == 4) { emit_modrm(text, 0, hard & 7, 4); emit_byte(text, 0x24); }
            else if ((addr & 7) == 5) { emit_modrm(text, 1, hard & 7, 5); emit_byte(text, 0); }
            else emit_modrm(text, 0, hard & 7, addr & 7);
        } else {
            if (w == 2) emit_byte(text, 0x66);
            emit_rex_wrb(text, w == 8 ? 1 : 0, hard, addr);
            emit_byte(text, 0x89);
            if ((addr & 7) == 4) { emit_modrm(text, 0, hard & 7, 4); emit_byte(text, 0x24); }
            else if ((addr & 7) == 5) { emit_modrm(text, 1, hard & 7, 5); emit_byte(text, 0); }
            else emit_modrm(text, 0, hard & 7, addr & 7);
        }
    }
    free(ops);
    free(out_addr);
}



void codegen(const IRModule *ir, EmitModule *out, int want_debug) {
    /* Backend dispatch point: everything below this function is the
     * x86-64 instruction selector; the arm64 selector is codegen64(). */
    if (target_current()->arch == TARGET_ARCH_ARM64) {
        codegen64(ir, out, want_debug);
        return;
    }
    /* Emit globals into the appropriate section (.rodata for read-only,
     * .data for initialized mutable, .bss for zero-initialized) and register
     * each as a defined symbol with its linkage binding. */
    size_t *global_off = NULL;
    uint16_t *global_shndx = NULL;
    if (ir->globals.len > 0) {
        global_off = malloc(ir->globals.len * sizeof(size_t));
        global_shndx = malloc(ir->globals.len * sizeof(uint16_t));
        if (!global_off || !global_shndx) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
    }
    for (size_t gi = 0; gi < ir->globals.len; gi++) {
        const IRGlobal *g = &ir->globals.data[gi];
        uint8_t binding = g->is_static ? 0 /* STB_LOCAL */ : 1 /* STB_GLOBAL */;
        uint16_t shndx;
        size_t off;
        size_t al = g->align > 0 ? (size_t)g->align : 8;
        if (al < 1) al = 1;
        if (g->is_tls) {
            /* __thread globals live in .tdata (initialized) or .tbss
             * (zero-init).  The linker assembles them into the TLS
             * template referenced by PT_TLS, and accesses resolve
             * via %fs:[TPOFF64]. */
            if (g->init_bytes) {
                shndx = SECT_TDATA;
                while (out->tdata.len % al) {
                    char z = 0; buffer_append(&out->tdata, &z, 1);
                }
                off = out->tdata.len;
                buffer_append(&out->tdata, g->init_bytes, g->size);
                if (al > out->tdata_align) out->tdata_align = al;
            } else {
                shndx = SECT_TBSS;
                while (out->tbss_size % al) out->tbss_size++;
                off = out->tbss_size;
                out->tbss_size += g->size;
                if (al > out->tbss_align) out->tbss_align = al;
            }
        } else if (g->is_readonly) {
            shndx = SECT_RODATA;
            while (out->rodata.len % al) {
                char z = 0; buffer_append(&out->rodata, &z, 1);
            }
            off = out->rodata.len;
            buffer_append(&out->rodata, g->init_bytes, g->size);
            if (al > out->rodata_align) out->rodata_align = al;
        } else if (g->init_bytes) {
            shndx = SECT_DATA;
            while (out->data.len % al) {
                char z = 0; buffer_append(&out->data, &z, 1);
            }
            off = out->data.len;
            buffer_append(&out->data, g->init_bytes, g->size);
            if (al > out->data_align) out->data_align = al;
        } else {
            shndx = SECT_BSS;
            while (out->bss_size % al) out->bss_size++;
            off = out->bss_size;
            out->bss_size += g->size;
            if (al > out->bss_align) out->bss_align = al;
        }
        uint8_t st_type = g->is_tls ? 6 /* STT_TLS */ : 1 /* STT_OBJECT */;
        emit_module_add_symbol(out, g->name, binding, st_type,
                               shndx, off, g->size);
        global_off[gi] = off;
        global_shndx[gi] = shndx;
        if (want_debug && !g->is_readonly) {
            /* Skip anonymous string literals (readonly); emit mutable globals. */
            DebugVar gv;
            memset(&gv, 0, sizeof(gv));
            gv.name = g->name;
            gv.file = (char *)g->loc.file;
            gv.line = g->loc.line;
            gv.kind = DBG_VAR_GLOBAL;
            gv.type_tag = DBG_TY_INT;
            gv.width = g->size;
            gv.is_unsigned = 0;
            gv.loc_kind = DBG_LOC_ADDR;
            gv.sym_name = g->name;
            gv.alloca_ssa = -1;
            gv.param_idx = -1;
            /* Section + offset for DW_OP_addr (PE may use sec_vaddr[] or
             * absolute symbols; ELF rebases symbols and passes NULL). */
            gv.addr_sect = (int)shndx;
            gv.addr_off = off;
            emit_module_add_dbg_global(out, &gv);
        }
    }

    /* Cross-function call patches (accumulated across every function). */
    CallPatch *call_patches = NULL;
    size_t num_call_patches = 0, cap_call_patches = 0;
    /* Function-address load patches (`&func` / function lvalue). */
    FnAddrPatch *fnaddr_patches = NULL;
    size_t num_fnaddr_patches = 0, cap_fnaddr_patches = 0;

    for (size_t i = 0; i < ir->functions.len; i++) {
        const IRFunction *fn = &ir->functions.data[i];
        const RAResult *ra = (const RAResult *)fn->ra;
        const RAResult *ra_xmm = (const RAResult *)fn->ra_xmm;
        curr_fn = fn;
        curr_out = out;
        spill_fwd_n = 0;
        spill_fwd_hold = 0;
        last_mov_dst = -1;
        trunc_fwd_v = -1;
        trunc_fwd_reg = -1;
        /* XMM spill stride follows -mavx512f (ZMM) vs default YMM. */
        curr_xmm_spill = host_has_avx512f() ? 64 : 32;
        size_t start_offset = out->text.len;
        int dbg_func_idx = -1;
        size_t prologue_end_pc = start_offset;
        DbgObs *dbg_obs = NULL;
        size_t num_dbg_obs = 0, cap_dbg_obs = 0;
        if (want_debug) {
            dbg_func_idx = emit_module_add_dbg_func(out, fn->name, fn->loc.file,
                                                    fn->loc.line, start_offset);
            /* A row for the function's own line, so the entry address maps to
             * a source location.  Without it a debugger that stops inside the
             * prologue reports a bare address and cannot show the frame. */
            if (fn->loc.file && fn->loc.line > 0)
                emit_module_add_dbg_line(out, fn->loc.file, fn->loc.line,
                                         fn->loc.col, start_offset);
        }

        /* ---- Prologue ---- */
        free(g_param_arrival);
        g_param_arrival = NULL;
        g_param_arrival_n = 0;
        /* Count leading PARAMs and preview which get a frame home so the
         * first CS collect can omit unused rbx/r12/r13 and shrink the
         * save area before alloca offsets are assigned. */
        int nparams = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            if (fn->insts.data[j].op == IR_PARAM) nparams++;
            else break;
        }
        if (nparams > MAX_PARAMS) nparams = MAX_PARAMS;
        int *ssa_def = codegen_build_defs(fn);
        codegen_set_def_count(fn);
        int *param_home_hint = NULL;
        if (nparams > 0) {
            param_home_hint = xmalloc((size_t)nparams * sizeof(int));
            memset(param_home_hint, 0, (size_t)nparams * sizeof(int));
            for (int p = 0; p < nparams; p++)
                if (param_will_get_frame_home(fn, ssa_def, p, NULL, NULL, NULL))
                    param_home_hint[p] = 1;
        }
        int cs_used[7];
        collect_callee_saved(ra, fn, cs_used, NULL, NULL, param_home_hint, nparams);
        free(param_home_hint);
        int cs_count = cs_used[0] + cs_used[1] + cs_used[2] + cs_used[3]
                     + cs_used[4] + cs_used[5] + cs_used[6];
        curr_cs_count = cs_count;
        int cs_save_area = 8 * cs_count;  /* bytes occupied by callee-saved reg pushes */

        /* Compute pinned-alloca frame area: byte-offset from rbp for each
         * IR_ALLOCA with alloca_bytes > 0.  Offsets are placed above the
         * spill areas (further from rbp, i.e. more negative).  The frame
         * layout below rbp is: [cs saves][GP spills][XMM spills][pinned allocas]. */
        int *alloca_off = xmalloc(fn->next_value_id * sizeof(int));
        for (int i = 0; i < fn->next_value_id; i++) alloca_off[i] = 0;
        int gp_spill_area = ra ? ra->stack_size : 0;
        int xmm_spill_area = ra_xmm ? ra_xmm->stack_size : 0;
        int pinned_area = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *inst = &fn->insts.data[j];
            if (inst->op == IR_ALLOCA && inst->alloca_bytes > 0 && inst->dst >= 0) {
                int bytes = inst->alloca_bytes;
                if (bytes % 8 != 0) bytes += 8 - (bytes % 8);
                int aln = (inst->imm >= 16) ? (int)inst->imm : 8;
                if (aln < 8) aln = 8;
                pinned_area += bytes;
                int abs_off = cs_save_area + gp_spill_area + xmm_spill_area + pinned_area;
                if (aln > 1 && (abs_off % aln) != 0)
                    abs_off += aln - (abs_off % aln);
                pinned_area = abs_off - (cs_save_area + gp_spill_area + xmm_spill_area);
                alloca_off[inst->dst] = -abs_off;
            }
        }

        /* Long-double (width 16) slot assignment.  ld values never live in
         * registers — each gets a fixed 16-byte slot addressed rbp-relative
         * via ld_off[v].  Locals reuse their pinned-alloca offset; operation
         * results and constants are packed into a dedicated ld area below the
         * pinned area.  ld params are handled in the param-binding loop
         * (positive stack offset).  Unassigned ld values keep ld_off = 0 and
         * are treated as slot 0 (only valid once every ld value is assigned). */
        int *ld_off = xmalloc(fn->next_value_id * sizeof(int));
        for (int i = 0; i < fn->next_value_id; i++) ld_off[i] = 0;
        int ld_area = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *inst = &fn->insts.data[j];
            if (!value_is_ld(fn, inst->dst)) continue;
            if (inst->op == IR_ALLOCA && inst->alloca_bytes > 0) {
                /* ld local: reuse its pinned-alloca slot (16-byte aligned). */
                ld_off[inst->dst] = alloca_off[inst->dst];
            } else if (inst->op == IR_CONST) {
                /* long-double constants load from .rodata via fldt .LC(%rip)
                 * at each use; no frame slot. */
            } else if (inst->op != IR_PARAM) {
                /* ld operation result: fresh 16-byte slot. */
                ld_area += 16;
                ld_off[inst->dst] = -(cs_save_area + gp_spill_area + xmm_spill_area + pinned_area + ld_area);
            }
        }

        int stack_size = gp_spill_area + xmm_spill_area + pinned_area + ld_area;
        if (!ra && stack_size == 0) stack_size = 8 * fn->next_value_id;
        if (stack_size % 16 != 0) stack_size += 16 - (stack_size % 16);

        /* Variadic save area stays at the bottom of the frame (rsp after
         * `sub $stack_size`) so va_start can recover it as [rbp - frame_down]
         * even if a later VLA moves rsp.  apply_args/result follow it. */
        int apply_args_rsp_off = -1, apply_result_rsp_off = -1, apply_saved_sp_rsp_off = -1;
        int aligned_call_saved_sp_rsp_off = -1;
        int bottom_extra = 0;
        if (fn->is_variadic && target_current()->os != TOS_WINDOWS)
            /* Always reserve the full SysV 176-byte area.  A GP-only
             * shrink is unsafe when the va_list escapes to a callee
             * (printf sets up ap and calls vfprintf, which va_args
             * doubles). */
            bottom_extra = 176;
        if (fn->needs_apply_args) {
            apply_args_rsp_off = bottom_extra;
            bottom_extra += APPLY_ARGS_SIZE;
        }
        if (fn->needs_apply) {
            apply_result_rsp_off = bottom_extra;
            bottom_extra += APPLY_RESULT_SIZE;
            apply_saved_sp_rsp_off = bottom_extra;
            bottom_extra += 8;
        }
        /* aligned_call used to lea rsp from the fixed frame, which lands on
         * a live VLA.  Keep a rbp-relative copy of the current rsp so we
         * can sub/and from it and restore after the call. */
        if (fn->has_dyn_alloca) {
            aligned_call_saved_sp_rsp_off = bottom_extra;
            bottom_extra += 8;
        }
        stack_size += bottom_extra;
        if (stack_size % 16 != 0) stack_size += 16 - (stack_size % 16);

        /* Alignment invariant: on entry rsp % 16 == 8 (call pushed ret).
         * After "push rbp" rsp % 16 == 0.  Each callee-saved push adds 8;
         * if odd count, we need one extra bump so that rsp (the save-area base)
         * ends up 16-aligned for the movaps stores. */
        curr_cs_count = cs_count;

        /* gcc -fomit-frame-pointer (default on x86-64 at -O1): when the
         * frame has no rbp-relative slots (no spills/pinned/ld/va/apply)
         * and no dyn alloca / debug frame / stack-passed args, skip
         * push/mov/pop %rbp.  CS-parity rule flips without push %rbp.
         * Full rsp-relative spill addressing + rbp-as-GPR still TODO. */
        int omit_fp = 0;
        int stack_params = 0;
        int needs_frame_addr = 0;
        if (target_current()->os == TOS_WINDOWS) {
            if (nparams > 4) stack_params = 1;
        } else {
            int gi = 0, xi = 0;
            int scalar_stack = 0;
            for (int p = 0; p < nparams; p++) {
                const IRInst *pi = &fn->insts.data[p];
                int is_ld = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                             value_is_ld(fn, pi->dst));
                /* MEMORY-class blobs / force_stack / long double still need
                 * a frame.  Ordinary 7th+ GP scalars may omit-fp on leaves. */
                if (pi->force_stack || is_ld || param_is_mem_blob(pi)) {
                    stack_params = 1;
                    break;
                }
                int is_f = !is_ld && (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                            value_is_float_class(fn, pi->dst));
                if (is_f) {
                    if (xi < 8) xi++;
                    else {
                        stack_params = 1;
                        break;
                    }
                } else {
                    if (gi < 6) gi++;
                    else scalar_stack = 1;
                }
            }
            /* Non-leaf + scalar stack args: keep the frame.  rsp-delta
             * across calls made remat-from-[rsp+N] unsafe in the bootstrap. */
            if (scalar_stack)
                stack_params = 2; /* provisional; cleared for leaves below */
        }
        int has_calls = 0;
        int has_even_stack_call = 0; /* n_stack even (incl. 0): needs rsp≡8 */
        for (size_t ji = 0; ji < fn->insts.len; ji++) {
            const IRInst *ci = &fn->insts.data[ji];
            if (ci->op == IR_FRAME_ADDR || ci->op == IR_RETURN_ADDR
                || ci->op == IR_STACK_SAVE)
                needs_frame_addr = 1;
            if (ci->op == IR_CALL || ci->op == IR_ASM) {
                has_calls = 1;
                /* Estimate SysV/Win stack slots; even count (0 included)
                 * cannot self-align from rsp≡0 via odd pushes. */
                int ng = 0, nx = 0, ns = 0;
                int is_win = (target_current()->os == TOS_WINDOWS);
                for (int k = 0; k < ci->call_nargs; k++) {
                    IRValue av = ci->call_args[k];
                    int is_ld = (av >= 0 && av < fn->next_value_id
                                 && value_is_ld(fn, av));
                    int is_f = !is_ld && av >= 0 && av < fn->next_value_id
                               && value_is_float_class(fn, av);
                    unsigned char flags = (ci->call_arg_on_stack
                                           && ci->call_arg_on_stack[k])
                                          ? ci->call_arg_on_stack[k] : 0;
                    if (flags & CALL_ARG_STACK) { ns++; continue; }
                    if (is_win) {
                        if (k >= 4 || is_ld) ns++;
                        else if (is_f) { /* xmm home */ }
                        else { /* gp home */ }
                    } else if (is_ld || is_f) {
                        if (is_f && nx < 8) nx++;
                        else ns++;
                    } else {
                        if (ng < 6) ng++;
                        else ns++;
                    }
                }
                if ((ns & 1) == 0) has_even_stack_call = 1;
            }
        }
        if (stack_params == 2)
            stack_params = has_calls ? 1 : 0;
        /* Spills and pinned allocas OK: all frame emits go through
         * frame_base_off.  ld_area still needs rbp (x87). */
        if (!fn->is_naked && !want_debug && !fn->has_dyn_alloca && !fn->is_variadic
            && !fn->needs_apply && !fn->needs_apply_args
            && ld_area == 0
            && bottom_extra == 0 && !stack_params && !needs_frame_addr
            && target_current()->arch == TARGET_ARCH_X86_64) {
            omit_fp = 1;
        }
        if (omit_fp) {
            /* Fold the 8-byte call-align pad into the prologue when the
             * frame would otherwise leave rsp≡0 and some call has an even
             * stack-arg count (incl. 0).  Odd-only stack-arg calls (e.g.
             * combine-stack's 3 pushes) self-align without a prologue sub. */
            if (has_calls && has_even_stack_call
                && ((cs_count * 8 + stack_size) & 15) == 0)
                stack_size += 8;
        } else {
            if ((cs_count & 1) != 0) stack_size += 8;
        }


        int frame_down = cs_save_area + stack_size;
        int apply_args_rbp_off = (apply_args_rsp_off >= 0)
            ? -(frame_down - apply_args_rsp_off) : 0;
        int apply_result_rbp_off = (apply_result_rsp_off >= 0)
            ? -(frame_down - apply_result_rsp_off) : 0;
        int apply_saved_sp_rbp_off = (apply_saved_sp_rsp_off >= 0)
            ? -(frame_down - apply_saved_sp_rsp_off) : 0;
        int aligned_call_saved_sp_rbp_off = (aligned_call_saved_sp_rsp_off >= 0)
            ? -(frame_down - aligned_call_saved_sp_rsp_off) : 0;

        /* SysV red zone skipped: this backend still uses push/pop for
         * SysV param materialization and several ALU temps; those writes
         * sit in the 128B red zone and clobber rbp-relative locals when
         * prologue omits `sub %rsp` (bitfield_packed_spill / unit prologue). */
        int prologue_stack = stack_size;
        int naked = fn->is_naked;
        if (naked) prologue_stack = 0;
        curr_omit_fp = omit_fp && !naked;
        curr_prologue_stack = prologue_stack;
        curr_rsp_delta = 0;

        ShrinkWrap sw = detect_shrink_wrap(fn);
        size_t sw_jcc_patch = 0;
        int sw_gate_ok = 0;
        if (!(sw.active && omit_fp && cs_count > 0 && !naked))
            sw.active = 0;

        size_t after_push_rbp_pc = out->text.len;
        size_t after_mov_rbp_pc = out->text.len;
        if (!naked && !omit_fp) {
        emit_byte(&out->text, 0x55);              /* pushq %rbp */
        after_push_rbp_pc = out->text.len;
        emit_rex_w(&out->text);
        emit_byte(&out->text, 0x89);
        emit_byte(&out->text, 0xE5);              /* movq %rsp, %rbp */
        after_mov_rbp_pc = out->text.len;
        if (want_debug && dbg_func_idx >= 0)
            emit_module_dbg_func_frame(out, dbg_func_idx, after_push_rbp_pc,
                                       after_mov_rbp_pc);

        }
        /* Windows x64 UWOP register numbers for callee-saved pushes after rbp. */
        int8_t win_pushed[8];
        int win_npushed = 0;
        memset(win_pushed, -1, sizeof win_pushed);
        if (target_current()->os == TOS_WINDOWS) {
            if (cs_used[0]) win_pushed[win_npushed++] = 3;  /* RBX */
            if (cs_used[1]) win_pushed[win_npushed++] = 12; /* R12 */
            if (cs_used[2]) win_pushed[win_npushed++] = 13; /* R13 */
            if (cs_used[3]) win_pushed[win_npushed++] = 6;  /* RSI */
            if (cs_used[4]) win_pushed[win_npushed++] = 7;  /* RDI */
            if (cs_used[5]) win_pushed[win_npushed++] = 14; /* R14 */
            if (cs_used[6]) win_pushed[win_npushed++] = 15; /* R15 */
        }
        (void)win_npushed;

        /* Materialize incoming SysV arg registers into their allocated
         * homes.  SysV AMD64 passes the first 6 INTEGER-class args in
         * RDI,RSI,RDX,RCX,R8,R9 and the first 8 SSE-class (float/double)
         * args in XMM0-XMM7, with the two counters independent.  Args that
         * don't fit in their class's registers are passed on the stack at
         * [rbp + 16 + 8*k].
         *
         * We first decide, per param, how it arrives (GP reg / XMM reg /
         * stack).  Then a push-then-pop dance (pushing every used arg
         * register, GP via `push`, XMM via `sub rsp,8; movsd [rsp],xmm`)
         * in reverse param order guarantees no clobber can lose data even
         * when a param's home is another param's source register. */
        /* Per-param arrival info.  arrive_reg = native register code, or -1
         * for stack-passed.  arrive_is_xmm tells which file arrive_reg is
         * in.  stack_off is the [rbp+..] offset for stack-passed args.
         * PARAMs are contiguous at function start (see ir.c lowering). */
        /* nparams already counted before the CS collect / frame layout. */
        int *arrive_reg = NULL;
        int *arrive_is_xmm = NULL;
        int *stack_off = NULL;
        if (nparams > 0) {
            arrive_reg = malloc((size_t)nparams * sizeof(int));
            arrive_is_xmm = malloc((size_t)nparams * sizeof(int));
            stack_off = malloc((size_t)nparams * sizeof(int));
            if (!arrive_reg || !arrive_is_xmm || !stack_off) {
                fprintf(stderr, "fakecc: OOM\n");
                exit(1);
            }
        }
        int gp_reg_idx = 0, xmm_reg_idx = 0, stack_arg_idx = 0;
        int win_arg_slot = 0;
        if (target_current()->os == TOS_WINDOWS) {
            int slot = 0;
            for (int p = 0; p < nparams; p++) {
                const IRInst *pi = &fn->insts.data[p];
                int is_float = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                                value_is_float_class(fn, pi->dst));
                int vecb = 0;
                if (is_float) {
                    vecb = value_vec_bytes(fn, pi->dst);
                    if (!vecb && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                        vecb = pi->width;
                }
                if (p < 4) {
                    if (is_float) {
                        arrive_reg[p] = p; /* XMM0..3 */
                        arrive_is_xmm[p] = 1;
                    } else {
                        arrive_reg[p] = WIN64_ARG_REGS[p];
                        arrive_is_xmm[p] = 0;
                    }
                    stack_off[p] = 16 + 8 * p;
                    slot++;
                } else {
                    int nslots = win64_stack_slots(is_float, vecb);
                    if (nslots > 1)
                        stack_idx_align(&slot, nslots * 8);
                    arrive_reg[p] = -1;
                    arrive_is_xmm[p] = 0;
                    stack_off[p] = 16 + 8 * slot;
                    slot += nslots;
                }
            }
            win_arg_slot = slot;
        } else {
            for (int p = 0; p < nparams; p++) {
                const IRInst *pi = &fn->insts.data[p];
                int is_ld = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                             value_is_ld(fn, pi->dst));
                int is_float = !is_ld && (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                                value_is_float_class(fn, pi->dst));
                int force_stack = pi->force_stack || is_ld;
                int vecb = is_float ? value_vec_bytes(fn, pi->dst) : 0;
                if (!vecb && is_float && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                    vecb = pi->width;
                int pal = flags_stack_align(0, vecb, pi->align16);
                if (is_ld && pal < 16) pal = 16;
                int nslots = vec_nslots(vecb, is_ld);
                int blob = param_is_mem_blob(pi);
                if (blob) {
                    nslots = (pi->alloca_bytes + 7) / 8;
                    if (nslots < 1) nslots = 1;
                }
                if (force_stack) {
                    /* long double or MEMORY-class eightbyte: stack only. */
                    stack_idx_align(&stack_arg_idx, pal);
                    arrive_reg[p] = -1;
                    arrive_is_xmm[p] = 0;
                    stack_off[p] = 16 + 8 * stack_arg_idx;
                    stack_arg_idx += nslots;
                    if (is_ld)
                        ld_off[pi->dst] = stack_off[p];
                } else if (is_float) {
                    if (xmm_reg_idx < 8) {
                        arrive_reg[p] = xmm_reg_idx; /* native XMM code 0..7 */
                        arrive_is_xmm[p] = 1;
                        xmm_reg_idx++;
                    } else {
                        arrive_reg[p] = -1;
                        arrive_is_xmm[p] = 0;
                        stack_idx_align(&stack_arg_idx, pal);
                        stack_off[p] = 16 + 8 * stack_arg_idx;
                        stack_arg_idx += nslots;
                    }
                } else {
                    if (gp_reg_idx < 6) {
                        arrive_reg[p] = SYSV_ARG_REGS[gp_reg_idx++];
                        arrive_is_xmm[p] = 0;
                    } else {
                        arrive_reg[p] = -1;
                        arrive_is_xmm[p] = 0;
                        stack_off[p] = 16 + 8 * stack_arg_idx++;
                    }
                }
            }
        }

        char *skip_body = xmalloc(fn->insts.len ? fn->insts.len : 1);
        memset(skip_body, 0, fn->insts.len ? fn->insts.len : 1);
        int *param_home_off = NULL;
        if (nparams > 0) {
            param_home_off = xmalloc((size_t)nparams * sizeof(int));
            memset(param_home_off, 0, (size_t)nparams * sizeof(int));
        }
        /* Scalar / aggregate -O0: PARAM is stored once into a pinned alloca
         * (full slot, or one eightbyte at ADDR / ADDR+imm).  Write the
         * incoming register there in the prologue and skip the body store. */
        for (int p = 0; p < nparams; p++) {
            int slot = -1, field_off = 0, store_i = -1;
            if (!param_will_get_frame_home(fn, ssa_def, p, &slot, &field_off,
                                           &store_i))
                continue;
            int off = alloca_off[slot];
            if (off == 0) continue;
            /* Stack-passed scalars: reuse the incoming [rbp+16+8*k] slot
             * (gcc -O0) instead of copying into a fresh alloca.  Only for
             * whole-slot homes (field_off==0) so aggregate eightbyte peels
             * keep their private storage. */
            if (arrive_reg && arrive_reg[p] < 0 && field_off == 0
                && stack_off && stack_off[p] != 0) {
                alloca_off[slot] = stack_off[p];
                param_home_off[p] = stack_off[p];
            } else {
                param_home_off[p] = off + field_off;
            }
            skip_body[store_i] = 1;
        }
        int nvals_f = fn->next_value_id > 0 ? fn->next_value_id : 1;
        /* Dead IR_STORE of ADDR into an alloca that is never LOADed — leftover
         * from INTEGER sret lowering (sret &q).  Skip before raw_uses so the
         * ADDR can fold away with the CALL.a sret dest. */
        {
            char *alloca_loaded = xmalloc((size_t)nvals_f);
            memset(alloca_loaded, 0, (size_t)nvals_f);
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                if (skip_body[uj]) continue;
                const IRInst *u = &fn->insts.data[uj];
                if (u->op == IR_LOAD && u->a >= 0 && u->a < nvals_f)
                    alloca_loaded[u->a] = 1;
            }
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                if (skip_body[uj]) continue;
                const IRInst *st = &fn->insts.data[uj];
                if (st->op != IR_STORE || st->a < 0 || st->a >= nvals_f
                    || st->b < 0 || st->b >= nvals_f)
                    continue;
                if (alloca_loaded[st->a]) continue;
                if (ssa_def[st->a] < 0) continue;
                if (fn->insts.data[ssa_def[st->a]].op != IR_ALLOCA) continue;
                if (ssa_def[st->b] < 0) continue;
                IRValue cur = st->b;
                int is_addr = 0;
                for (int d = 0; d < 4 && cur >= 0 && cur < nvals_f; d++) {
                    if (ssa_def[cur] < 0) break;
                    const IRInst *x = &fn->insts.data[ssa_def[cur]];
                    if (x->op == IR_ADDR || x->op == IR_GADDR) { is_addr = 1; break; }
                    if (x->op == IR_COPY) { cur = x->a; continue; }
                    break;
                }
                if (is_addr) skip_body[uj] = 1;
            }
            free(alloca_loaded);
        }
        int *ssa_uses_f = xmalloc((size_t)nvals_f * sizeof(int));
        memset(ssa_uses_f, 0, (size_t)nvals_f * sizeof(int));
        char *needed = xmalloc((size_t)nvals_f);
        memset(needed, 0, (size_t)nvals_f);
        /* Raw-IR operand use counts (no addressing folds): gates whether a
         * materialized address can be re-folded into [base+index] at the
         * only adjacent dereference. */
        int *raw_uses = xmalloc((size_t)nvals_f * sizeof(int));
        memset(raw_uses, 0, (size_t)nvals_f * sizeof(int));
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj]) continue;
            const IRInst *u = &fn->insts.data[uj];
            if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                continue;
            if (u->op != IR_ADDR && u->a >= 0)
                raw_uses[u->a]++;
            if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM && u->b >= 0)
                raw_uses[u->b]++;
            if (u->op == IR_SELECT && u->c >= 0 && u->c < nvals_f)
                raw_uses[u->c]++;
            if ((u->op == IR_VNARROW
                 || u->op == IR_VADD || u->op == IR_VSUB || u->op == IR_VMUL
                 || u->op == IR_VDIV || u->op == IR_VBAND || u->op == IR_VBOR
                 || u->op == IR_VBXOR)
                && u->dst >= 0)
                raw_uses[u->dst]++;
            if (u->op == IR_VNARROW) {
                if (u->c >= 0) raw_uses[u->c]++;
                if (u->d >= 0) raw_uses[u->d]++;
                for (int uk = 0; uk < u->call_nargs; uk++)
                    if (u->call_args[uk] >= 0) raw_uses[u->call_args[uk]]++;
            }
            if (u->op == IR_CALL) {
                if (u->call_callee >= 0) raw_uses[u->call_callee]++;
                for (int uk = 0; uk < u->call_nargs; uk++)
                    if (u->call_args[uk] >= 0) raw_uses[u->call_args[uk]]++;
            }
        }
        /* Uses that survive addressing-mode folding.  A dereference that
         * becomes [rbp+disp] does not read its pointer SSA, and a pure ADD /
         * MUL / extend / COPY whose own result then has no remaining use
         * does not read its inputs either.  Walking backward matches def-
         * before-use order for these temporary address values. */
        int *uses_left = xmalloc((size_t)nvals_f * sizeof(int));
        memcpy(uses_left, raw_uses, (size_t)nvals_f * sizeof(int));
        for (size_t uj = fn->insts.len; uj-- > 0; ) {
            if (skip_body[uj]) continue;
            const IRInst *u = &fn->insts.data[uj];
            if (deref_folds_addr(ir, fn, ssa_def, alloca_off, raw_uses, u, uj)
                && u->a >= 0 && u->a < nvals_f && uses_left[u->a] > 0)
                uses_left[u->a]--;
            if (call_integer_sret_folds(fn, ssa_def, alloca_off, u)
                && u->a >= 0 && u->a < nvals_f && uses_left[u->a] > 0)
                uses_left[u->a]--;
            /* Live lea-folded GEPs read the index, not GADDR/MUL SSA. */
            if (u->op == IR_ADD && u->dst >= 0 && u->dst < nvals_f
                && uses_left[u->dst] > 0) {
                IRValue li = -1;
                int lsc = 0;
                const char *ln = NULL;
                if (match_lea_local_gep(ir, fn, ssa_def, u, &li, &lsc, &ln)) {
                    if (u->a >= 0 && u->a < nvals_f && uses_left[u->a] > 0)
                        uses_left[u->a]--;
                    if (u->b >= 0 && u->b < nvals_f && uses_left[u->b] > 0)
                        uses_left[u->b]--;
                    continue;
                }
            }
            if (pure_addr_op(u->op) && u->dst >= 0 && u->dst < nvals_f
                && uses_left[u->dst] == 0) {
                if (u->a >= 0 && u->a < nvals_f && uses_left[u->a] > 0)
                    uses_left[u->a]--;
                if (u->op != IR_SEXT && u->op != IR_ZEXT
                    && u->b >= 0 && u->b < nvals_f && uses_left[u->b] > 0)
                    uses_left[u->b]--;
                continue;
            }
            /* Compound-literal ADDR → COPY → folded field stores: drop the
             * COPY's hold on the ADDR so lea of &r/&tmp is skipped (init). */
            if (is_foldable_addr_copy(fn, ssa_def, u)
                && u->dst >= 0 && u->dst < nvals_f && uses_left[u->dst] == 0
                && u->a >= 0 && u->a < nvals_f && uses_left[u->a] > 0)
                uses_left[u->a]--;
        }
        /* Single root-marking pass: fills both the "must have a register"
         * set and last-use counts, taking addressing-mode folds into account
         * (a folded dereference reuses base/index SSA roots, not the
         * intermediate address value). */
        codegen_mark_needed_and_uses(ir, fn, ssa_def, alloca_off, skip_body,
                                    needed, ssa_uses_f, raw_uses, uses_left);

        /* ---- Fused integer-compare → conditional branch ----
         * gcc -O0 emits `cmp; j<cc>` for `if (a < b)`.  Without fusion the
         * comparison is materialized as 0/1 (xor/setcc/mov/test) and the
         * CBR tests that value.  When the compare feeds ONLY the adjacent
         * branch (optionally through one ==0 / !=0 wrapper, i.e. `!(a<b)`),
         * skip both value-materializing instructions and branch on flags. */
        size_t ninst_f = fn->insts.len ? fn->insts.len : 1;
        /* Latest instruction that uses each SSA value as a GEP base
         * (LOAD/STORE address or an 8-byte ADD input).  The memory-ALU
         * fusion below asks this once per adjacent pair; scanning the
         * rest of the function there is quadratic on large -O1 bodies
         * such as the compiler's own passes. */
        int *gep_last = xmalloc((size_t)nvals_f * sizeof(int));
        for (int gi = 0; gi < nvals_f; gi++) gep_last[gi] = -1;
        for (size_t wk = 0; wk < fn->insts.len; wk++) {
            const IRInst *w = &fn->insts.data[wk];
            if ((w->op == IR_LOAD_PTR || w->op == IR_STORE_PTR)
                && w->a >= 0 && w->a < nvals_f)
                gep_last[w->a] = (int)wk;
            if (w->op == IR_ADD && w->width == 8) {
                if (w->a >= 0 && w->a < nvals_f) gep_last[w->a] = (int)wk;
                if (w->b >= 0 && w->b < nvals_f) gep_last[w->b] = (int)wk;
            }
        }
        char *fused_skip = xmalloc(ninst_f);
        /* Sole-use GADDR→COPY: rematerialize lea into the COPY dest (see
         * pass below).  Indexed by COPY instruction index. */
        char *gaddr_lea_at_copy = xmalloc(ninst_f);
        memset(gaddr_lea_at_copy, 0, ninst_f);
        char *mask_nop = xmalloc(ninst_f);
        /* Arithmetic LEA: ADD -> lea disp(base,index,scale).  -1 = inactive. */
        IRValue *arith_lea_base = xmalloc(ninst_f * sizeof(IRValue));
        IRValue *arith_lea_idx = xmalloc(ninst_f * sizeof(IRValue));
        int *arith_lea_sc = xmalloc(ninst_f * sizeof(int));
        int32_t *arith_lea_disp = xmalloc(ninst_f * sizeof(int32_t));
        char *div_lea_rax = xmalloc(nvals_f ? (size_t)nvals_f : 1);
        memset(div_lea_rax, 0, nvals_f ? (size_t)nvals_f : 1);
        int *fused_cmp_at = xmalloc(ninst_f * sizeof(int));
        int *fused_test_at = xmalloc(ninst_f * sizeof(int));
        /* Parallel to fused_test_at: LOAD_PTR width-1 index for
         * `test %maskb, mem` (sieve is_prime). -1 = imm/reg form. */
        int *fused_test_ld = xmalloc(ninst_f * sizeof(int));
        IRValue *fused_test_mask = xmalloc(ninst_f * sizeof(IRValue));
        /* Sibling SELECT after a fused test of the same BAND: cmov only
         * (flags still live; re-remat would clobber the prior cmov dst). */
        char *fused_test_flags_only = xmalloc(ninst_f);
        char *fused_inv_at = xmalloc(ninst_f);
        char *fused_cmp_mem = xmalloc(ninst_f);
        int *fused_cmp_mem_off = xmalloc(ninst_f * sizeof(int));
        int *fused_ovf_at = xmalloc(ninst_f * sizeof(int));
        /* EQ/NE vs 0 of a sole-use ZF ALU → xor; alu; setcc (no test). */
        int *alu_setcc_at = xmalloc(ninst_f * sizeof(int));
        /* ADD/SUB sole-use → EQ/NE 0 → CBR: alu; jcc (empty-loop countdown). */
        int *alu_cbr_at = xmalloc(ninst_f * sizeof(int));
        int *alu_mem_off = xmalloc(ninst_f * sizeof(int));
        char *alu_mem_side = xmalloc(ninst_f); /* 0=none 1=b 2=a */
        char *ovf_keep_flags = xmalloc(ninst_f);
        int *ovf_wrap_off = xmalloc(ninst_f * sizeof(int));
        int *ovf_wrap_w = xmalloc(ninst_f * sizeof(int));
        int *carry_hi_at = xmalloc(ninst_f * sizeof(int));
        char *carry_is_sub = xmalloc(ninst_f);
        char *carry_zero_hi = xmalloc(ninst_f);
        int *mul_hi_at = xmalloc(ninst_f * sizeof(int));
        int *divmod_at = xmalloc(ninst_f * sizeof(int));
        int *alu_ld_at = xmalloc(ninst_f * sizeof(int));
        /* ADD(acc,x) sole-use into BXOR with (x+x)/(x<<1): emit
         * add-in-place; lea; xor into the BXOR dst home (gcc cfg). */
        int *acc_lea_bxor_at = xmalloc(ninst_f * sizeof(int));
        uint8_t *ptr_rmw_op = xmalloc(ninst_f ? ninst_f : 1);
        IRValue *ptr_rmw_val = xmalloc(ninst_f * sizeof(IRValue));
        memset(ptr_rmw_op, 0, ninst_f ? ninst_f : 1);
        memset(fused_skip, 0, ninst_f);
        memset(mask_nop, 0, ninst_f);
        memset(carry_is_sub, 0, ninst_f);
        memset(carry_zero_hi, 0, ninst_f);
        memset(ovf_keep_flags, 0, ninst_f);
        memset(ovf_wrap_off, 0, ninst_f * sizeof(int));
        memset(ovf_wrap_w, 0, ninst_f * sizeof(int));
        for (size_t uj = 0; uj < ninst_f; uj++) {
            fused_cmp_at[uj] = -1;
            fused_test_at[uj] = -1;
            fused_test_ld[uj] = -1;
            fused_test_mask[uj] = -1;
            fused_test_flags_only[uj] = 0;
            fused_cmp_mem[uj] = 0;
            fused_cmp_mem_off[uj] = 0;
            fused_ovf_at[uj] = -1;
            alu_setcc_at[uj] = -1;
            alu_cbr_at[uj] = -1;
            alu_mem_off[uj] = 0;
            alu_mem_side[uj] = 0;
            carry_hi_at[uj] = -1;
            mul_hi_at[uj] = -1;
            divmod_at[uj] = -1;
            alu_ld_at[uj] = -1;
            acc_lea_bxor_at[uj] = -1;
            ptr_rmw_val[uj] = -1;
            arith_lea_base[uj] = -1;
            arith_lea_idx[uj] = -1;
            arith_lea_sc[uj] = -1;
            arith_lea_disp[uj] = 0;
        }
        memset(fused_inv_at, 0, ninst_f);
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj]) continue;
            if (cb->a < 0 || cb->a >= fn->next_value_id || ssa_def[cb->a] < 0)
                continue;
            int wi = ssa_def[cb->a];
            const IRInst *w = &fn->insts.data[wi];
            int is_int_cmp = (w->op == IR_EQ || w->op == IR_NE || w->op == IR_LT
                              || w->op == IR_LE || w->op == IR_GT || w->op == IR_GE);
            int ci = -1, invert = 0;
            if (is_int_cmp && cg_real_delta(fn, wi, uj) == 0 && ssa_uses_f[w->dst] == 1) {
                ci = wi;
            } else if ((w->op == IR_EQ || w->op == IR_NE)
                       && cg_real_delta(fn, wi, uj) == 0 && ssa_uses_f[w->dst] == 1
                       && w->a >= 0 && w->a < fn->next_value_id
                       && ssa_def[w->a] >= 0) {
                int64_t wz;
                int pj = ssa_def[w->a];
                const IRInst *p = &fn->insts.data[pj];
                int p_cmp = (p->op == IR_EQ || p->op == IR_NE || p->op == IR_LT
                             || p->op == IR_LE || p->op == IR_GT || p->op == IR_GE);
                if (p_cmp && (size_t)wi == (size_t)pj + 1
                    && ssa_uses_f[p->dst] == 1
                    && ssa_const_imm(fn, ssa_def, w->b, &wz) && wz == 0) {
                    ci = pj;
                    invert = (w->op == IR_EQ);
                }
            }
            if (ci < 0) continue;
            const IRInst *cmp = &fn->insts.data[ci];
            if (skip_body[ci]) continue;
            fused_cmp_at[uj] = ci;
            fused_inv_at[uj] = (char)invert;
            fused_skip[ci] = 1;
            if (wi != ci) fused_skip[wi] = 1;
            /* Fold cmp imm (incl. sole-use ZEXT of CONST) and cmpl $imm, mem. */
            mark_reg(needed, ssa_uses_f, nvals_f, cmp->a);
            int64_t cimm = 0;
            int cb_imm = 0;
            if (ssa_const_imm(fn, ssa_def, cmp->b, &cimm) && imm_fits_i32(cimm)) {
                cb_imm = 1;
                /* Imm is embedded in cmpl; drop a private CONST (roots already
                 * marked it via the fused-away LT). */
                if (cmp->b >= 0 && cmp->b < nvals_f && raw_uses[cmp->b] == 1)
                    needed[cmp->b] = 0;
            } else if (cmp->b >= 0 && cmp->b < nvals_f && raw_uses[cmp->b] == 1
                       && value_unique_def(fn, cmp->b) && ssa_def[cmp->b] >= 0) {
                const IRInst *x = &fn->insts.data[ssa_def[cmp->b]];
                if ((x->op == IR_ZEXT || x->op == IR_TRUNC || x->op == IR_COPY)
                    && ssa_const_imm(fn, ssa_def, x->a, &cimm) && cimm >= 0
                    && imm_fits_i32(cimm)) {
                    cb_imm = 1;
                    fused_skip[ssa_def[cmp->b]] = 1;
                    needed[cmp->b] = 0;
                    if (x->a >= 0 && x->a < nvals_f && raw_uses[x->a] == 1)
                        needed[x->a] = 0;
                }
            }
            if (!cb_imm)
                mark_reg(needed, ssa_uses_f, nvals_f, cmp->b);
            if (cb_imm && cmp->a >= 0 && cmp->a < nvals_f && raw_uses[cmp->a] == 1
                && ssa_def[cmp->a] >= 0) {
                int li = ssa_def[cmp->a];
                const IRInst *ld = &fn->insts.data[li];
                int loff = 0;
                if ((ld->op == IR_LOAD || ld->op == IR_LOAD_PTR) && ld->width == 4
                    && !skip_body[li] && !fused_skip[li]
                    && fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &loff, 0))
                    fused_skip[li] = 1;
            }
            /* Sole-use frame load on one side of a fused compare stays in
             * its slot (`cmp %reg, off(%rbp)`).  Only when nothing between
             * the load and the compare can write. */
            if (!cb_imm && !cmp->is_float) {
                int cwidth = cmp->width > 0 ? cmp->width : 8;
                IRValue side[2];
                side[0] = cmp->b;
                side[1] = cmp->a;
                for (int s = 0; s < 2; s++) {
                    IRValue sv = side[s];
                    if (sv < 0 || sv >= nvals_f || raw_uses[sv] != 1) continue;
                    if (!value_unique_def(fn, sv) || ssa_def[sv] < 0) continue;
                    int li = ssa_def[sv];
                    if (li < 0 || li >= ci || skip_body[li] || fused_skip[li])
                        continue;
                    const IRInst *ld = &fn->insts.data[li];
                    int loff = 0;
                    int dirty = 0;
                    int k;
                    if (ld->is_volatile) continue;
                    if ((ld->op != IR_LOAD && ld->op != IR_LOAD_PTR)
                        || (ld->width != 4 && ld->width != 8)
                        || ld->width != cwidth) continue;
                    if (!fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &loff, 0)
                        || loff == 0)
                        continue;
                    for (k = li + 1; k < ci; k++) {
                        IROpcode kop;
                        if (skip_body[k] || fused_skip[k]) continue;
                        if (fn->insts.data[k].is_volatile) {
                            dirty = 1;
                            break;
                        }
                        kop = fn->insts.data[k].op;
                        /* Address math for the other operand (un->degree)
                         * sits between the frame load and the compare.
                         * Anything that can write memory blocks the fold. */
                        switch (kop) {
                        case IR_LOAD: case IR_LOAD_PTR: case IR_CONST:
                        case IR_COPY: case IR_ZEXT: case IR_SEXT: case IR_TRUNC:
                        case IR_DBG_VALUE: case IR_ADD: case IR_SUB: case IR_MUL:
                        case IR_DIV: case IR_MOD: case IR_NEG: case IR_BAND:
                        case IR_BOR: case IR_BXOR: case IR_BNOT: case IR_SHL:
                        case IR_SHR: case IR_ADDR: case IR_GADDR:
                        case IR_GADDR_TLS: case IR_FADDR: case IR_PARAM:
                        case IR_EQ: case IR_NE: case IR_LT: case IR_LE:
                        case IR_GT: case IR_GE:
                            continue;
                        default:
                            dirty = 1;
                            break;
                        }
                        if (dirty) break;
                    }
                    if (dirty) continue;
                    fused_skip[li] = 1;
                    fused_cmp_mem[uj] = (char)(s == 0 ? 1 : 2);
                    fused_cmp_mem_off[uj] = loff;
                    break;
                }
            }
        }
        /* Fuse adjacent BAND(x, imm) + CBR (and EQ/NE(BAND(x, imm), 0) + CBR)
         * into a single `test $imm, %reg; jz/jnz` (eliminates mov + and + test). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj]) continue;
            int ai = -1;
            int inv = 0;
            if (fused_cmp_at[uj] < 0) {
                /* Allow multi-use BAND(x,imm): still emit test $imm on x for
                 * the CBR; only fused_skip the BAND when it is sole-use. */
                if (cb->a >= 0 && cb->a < nvals_f && raw_uses[cb->a] >= 1
                    && value_unique_def(fn, cb->a) && ssa_def[cb->a] >= 0) {
                    int cand_ai = ssa_def[cb->a];
                    /* Allow trailing IR_COPY / IR_CONST (phi copies) between
                     * BAND(x, imm) and CBR as long as x is not overwritten. */
                    int real_gap = 0;
                    for (int gk = cand_ai + 1; gk < (int)uj; gk++)
                        if (fn->insts.data[gk].op != IR_DBG_VALUE) real_gap++;
                    /* At most four real instructions between BAND and CBR.
                     * Debug markers do not count: they emit no code. */
                    if (cand_ai < (int)uj && real_gap <= 4) {
                        const IRInst *b0 = &fn->insts.data[cand_ai];
                        int gap_ok = (b0->op == IR_BAND && !b0->is_float);
                        if (gap_ok && cand_ai + 1 < (int)uj) {
                            IRValue bx = b0->a;
                            int64_t tmp_c = 0;
                            if (ssa_const_imm_chain(fn, ssa_def, b0->a, &tmp_c))
                                bx = b0->b;
                            int bxh = gp_home(ra, bx);
                            if (bxh < 0) gap_ok = 0;
                            for (int gk = cand_ai + 1; gk < (int)uj && gap_ok; gk++) {
                                if (skip_body[gk] || fused_skip[gk]) continue;
                                const IRInst *gi = &fn->insts.data[gk];
                                if (gi->op != IR_COPY && gi->op != IR_CONST
                                    && gi->op != IR_DBG_VALUE) {
                                    gap_ok = 0; break;
                                }
                                if (gi->dst == bx || gi->dst == b0->a || gi->dst == b0->b
                                    || (gi->dst >= 0 && gp_home(ra, gi->dst) == bxh)) {
                                    gap_ok = 0; break;
                                }
                            }
                        }
                        if (gap_ok) {
                            ai = cand_ai;
                            inv = 0;
                        }
                    }
                }
            } else if (!fused_cmp_mem[uj]) {
                int ci = fused_cmp_at[uj];
                const IRInst *cmp = &fn->insts.data[ci];
                int64_t cz = 1;
                if ((cmp->op == IR_EQ || cmp->op == IR_NE)
                    && ssa_const_imm(fn, ssa_def, cmp->b, &cz) && cz == 0
                    && cmp->a >= 0 && cmp->a < nvals_f && raw_uses[cmp->a] == 1
                    && value_unique_def(fn, cmp->a) && ssa_def[cmp->a] >= 0
                    && cg_real_delta(fn, ssa_def[cmp->a], (size_t)ci) == 0) {
                    ai = ssa_def[cmp->a];
                    inv = ((cmp->op == IR_EQ) ? 1 : 0) ^ (fused_inv_at[uj] ? 1 : 0);
                }
            }
            if (ai < 0 || skip_body[ai] || fused_skip[ai]) continue;
            const IRInst *band = &fn->insts.data[ai];
            if (band->op != IR_BAND || band->is_float) continue;
            if (band->width != 4 && band->width != 8) continue;
            int64_t bimm = 0;
            int ok = 0;
            if (ssa_const_imm_chain(fn, ssa_def, band->b, &bimm)
                && (imm_fits_i32(bimm) || imm_fits_bitwise_u32(bimm)))
                ok = 1;
            else if (ssa_const_imm_chain(fn, ssa_def, band->a, &bimm)
                     && (imm_fits_i32(bimm) || imm_fits_bitwise_u32(bimm)))
                ok = 1;
            if (!ok) continue;
            {
                int64_t d2 = 0;
                if (ssa_const_imm_chain(fn, ssa_def, band->a, &d2)
                    && ssa_const_imm_chain(fn, ssa_def, band->b, &d2))
                    continue;
            }
            fused_cmp_at[uj] = -1;
            fused_test_at[uj] = ai;
            fused_inv_at[uj] = (char)inv;
            /* Skip BAND only when the test fully replaces it. */
            if (band->dst >= 0 && band->dst < nvals_f
                && raw_uses[band->dst] == 1)
                fused_skip[ai] = 1;
        }
        /* BAND(zext(load8), mask) + CBR/SELECT → `test %maskb, mem; jcc/cmov`.
         * Same-width byte TEST only (no widened mem-source ALU write).
         * ZEXT/COPY peel is flags-only: (zext8(m) & mask) != 0 iff
         * (m & mask8) != 0.  Refuse SEXT.  O1 only.
         * Multiple SELECTs may share one BAND (sieve count+sum); fuse only
         * when every use of the BAND is such a consumer. */
        if (g_codegen_o1_mode) {
            int *tm_band_li = xmalloc(ninst_f * sizeof(int));
            IRValue *tm_band_mask = xmalloc(ninst_f * sizeof(IRValue));
            char *tm_band_done = xmalloc(ninst_f);
            int *tm_band_last = xmalloc(ninst_f * sizeof(int));
            for (size_t zj = 0; zj < ninst_f; zj++) {
                tm_band_li[zj] = -1;
                tm_band_mask[zj] = -1;
                tm_band_done[zj] = 0;
                tm_band_last[zj] = -1;
            }
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                const IRInst *cb = &fn->insts.data[uj];
                int is_sel = (cb->op == IR_SELECT && !cb->is_float);
                if (cb->op != IR_CBR && !is_sel) continue;
                if (skip_body[uj] || fused_test_at[uj] >= 0) continue;
                int ai = -1;
                int inv = 0;
                int cmp_skip = -1;
                if (is_sel) {
                    /* SELECT cond: BAND, or EQ/NE 0 of BAND, through COPY. */
                    IRValue cond = cb->c;
                    if (cond < 0 || cond >= nvals_f) continue;
                    IRValue cur = cond;
                    for (int depth = 0; depth < 4 && cur >= 0 && cur < nvals_f;
                         depth++) {
                        if (!value_unique_def(fn, cur) || ssa_def[cur] < 0)
                            break;
                        int di = ssa_def[cur];
                        if (skip_body[di]) break;
                        const IRInst *d = &fn->insts.data[di];
                        if (d->op == IR_COPY) {
                            cur = d->a;
                            continue;
                        }
                        if (d->op == IR_BAND && !d->is_float) {
                            ai = di;
                            inv = 0;
                            break;
                        }
                        if ((d->op == IR_EQ || d->op == IR_NE)
                            && !fused_skip[di]) {
                            int64_t cz = 1;
                            if (!ssa_const_imm(fn, ssa_def, d->b, &cz)
                                || cz != 0)
                                break;
                            if (d->a < 0 || d->a >= nvals_f
                                || !value_unique_def(fn, d->a)
                                || ssa_def[d->a] < 0)
                                break;
                            int bi = ssa_def[d->a];
                            if (skip_body[bi] || fused_skip[bi]) break;
                            if (fn->insts.data[bi].op != IR_BAND
                                || fn->insts.data[bi].is_float)
                                break;
                            /* Peel COPY between BAND and EQ/NE. */
                            IRValue bcur = d->a;
                            int bdi = bi;
                            for (int pd = 0; pd < 3; pd++) {
                                if (fn->insts.data[bdi].op == IR_BAND) break;
                                if (fn->insts.data[bdi].op != IR_COPY) {
                                    bdi = -1; break;
                                }
                                bcur = fn->insts.data[bdi].a;
                                if (bcur < 0 || bcur >= nvals_f
                                    || ssa_def[bcur] < 0) {
                                    bdi = -1; break;
                                }
                                bdi = ssa_def[bcur];
                            }
                            if (bdi < 0 || fn->insts.data[bdi].op != IR_BAND)
                                break;
                            ai = bdi;
                            cmp_skip = di;
                            inv = (d->op == IR_EQ) ? 1 : 0;
                            break;
                        }
                        break;
                    }
                } else if (fused_cmp_at[uj] < 0) {
                    if (cb->a >= 0 && cb->a < nvals_f && raw_uses[cb->a] == 1
                        && value_unique_def(fn, cb->a) && ssa_def[cb->a] >= 0) {
                        int cand_ai = ssa_def[cb->a];
                        int real_gap = 0;
                        for (int gk = cand_ai + 1; gk < (int)uj; gk++)
                            if (fn->insts.data[gk].op != IR_DBG_VALUE) real_gap++;
                        if (cand_ai < (int)uj && real_gap <= 4) {
                            const IRInst *b0 = &fn->insts.data[cand_ai];
                            int gap_ok = (b0->op == IR_BAND && !b0->is_float);
                            if (gap_ok && cand_ai + 1 < (int)uj) {
                                for (int gk = cand_ai + 1; gk < (int)uj && gap_ok; gk++) {
                                    if (skip_body[gk] || fused_skip[gk]) continue;
                                    const IRInst *gi = &fn->insts.data[gk];
                                    if (gi->op != IR_COPY && gi->op != IR_CONST
                                        && gi->op != IR_DBG_VALUE) {
                                        gap_ok = 0; break;
                                    }
                                }
                            }
                            if (gap_ok) { ai = cand_ai; inv = 0; }
                        }
                    }
                } else if (!fused_cmp_mem[uj]) {
                    int ci = fused_cmp_at[uj];
                    const IRInst *cmp = &fn->insts.data[ci];
                    int64_t cz = 1;
                    if ((cmp->op == IR_EQ || cmp->op == IR_NE)
                        && ssa_const_imm(fn, ssa_def, cmp->b, &cz) && cz == 0
                        && cmp->a >= 0 && cmp->a < nvals_f && raw_uses[cmp->a] == 1
                        && value_unique_def(fn, cmp->a) && ssa_def[cmp->a] >= 0) {
                        int bi = ssa_def[cmp->a];
                        int gap_ok = (bi >= 0 && !skip_body[bi] && !fused_skip[bi]
                                      && fn->insts.data[bi].op == IR_BAND
                                      && !fn->insts.data[bi].is_float);
                        for (int gk = bi + 1; gk < ci && gap_ok; gk++) {
                            if (skip_body[gk] || fused_skip[gk]) continue;
                            const IRInst *gi = &fn->insts.data[gk];
                            if (gi->op == IR_DBG_VALUE || gi->op == IR_COPY
                                || gi->op == IR_CONST || gi->op == IR_ZEXT)
                                continue;
                            gap_ok = 0;
                        }
                        if (gap_ok) {
                            ai = bi;
                            inv = ((cmp->op == IR_EQ) ? 1 : 0) ^ (fused_inv_at[uj] ? 1 : 0);
                        }
                    }
                }
                if (ai < 0 || skip_body[ai]) continue;
                /* Already fused this BAND for a sibling SELECT/CBR. */
                if (tm_band_done[ai]) {
                    int flags_ok = 0;
                    if (is_sel && tm_band_last[ai] >= 0
                        && (int)uj > tm_band_last[ai]) {
                        flags_ok = 1;
                        for (int gk = tm_band_last[ai] + 1; gk < (int)uj;
                             gk++) {
                            if (skip_body[gk] || fused_skip[gk]) continue;
                            IROpcode gop = fn->insts.data[gk].op;
                            if (gop == IR_DBG_VALUE || gop == IR_COPY
                                || gop == IR_CONST)
                                continue;
                            if (gop == IR_SELECT && fused_test_at[gk] == ai)
                                continue;
                            flags_ok = 0;
                            break;
                        }
                        /* Same polarity required to reuse flags. */
                        if (flags_ok
                            && fused_inv_at[tm_band_last[ai]] != (char)inv)
                            flags_ok = 0;
                    }
                    fused_cmp_at[uj] = -1;
                    fused_test_at[uj] = ai;
                    fused_test_ld[uj] = tm_band_li[ai];
                    fused_test_mask[uj] = tm_band_mask[ai];
                    fused_inv_at[uj] = (char)inv;
                    fused_test_flags_only[uj] = (char)flags_ok;
                    if (cmp_skip >= 0) fused_skip[cmp_skip] = 1;
                    if (is_sel) tm_band_last[ai] = (int)uj;
                    continue;
                }
                if (fused_skip[ai]) continue;
                const IRInst *band = &fn->insts.data[ai];
                if (band->op != IR_BAND || band->is_float) continue;
                if (band->dst < 0 || band->dst >= nvals_f) continue;
                int bru = raw_uses[band->dst];
                if (bru < 1) continue;
                /* Sole use: always ok.  Multi-use: every use must be a
                 * SELECT/CBR (or sole-use EQ/NE 0 thereof) we can fuse. */
                if (bru > 1) {
                    int covered = 0, bad = 0;
                    for (size_t vk = 0; vk < fn->insts.len && !bad; vk++) {
                        if (skip_body[vk]) continue;
                        const IRInst *u = &fn->insts.data[vk];
                        int hits = 0;
                        if (u->a == band->dst) hits = 1;
                        if (u->b == band->dst) hits = 1;
                        if (u->op == IR_SELECT && u->c == band->dst) hits = 1;
                        if (!hits) continue;
                        if (u->op == IR_SELECT && !u->is_float
                            && u->c == band->dst) {
                            covered++;
                            continue;
                        }
                        if (u->op == IR_CBR && u->a == band->dst) {
                            covered++;
                            continue;
                        }
                        if ((u->op == IR_EQ || u->op == IR_NE)
                            && u->a == band->dst) {
                            int64_t cz = 1;
                            if (!ssa_const_imm(fn, ssa_def, u->b, &cz)
                                || cz != 0 || raw_uses[u->dst] < 1) {
                                bad = 1; break;
                            }
                            /* Each use of the EQ/NE must be SELECT/CBR. */
                            int sub = 0, subbad = 0;
                            for (size_t wk = 0; wk < fn->insts.len; wk++) {
                                if (skip_body[wk]) continue;
                                const IRInst *w = &fn->insts.data[wk];
                                int wh = 0;
                                if (w->a == u->dst) wh = 1;
                                if (w->op == IR_SELECT && w->c == u->dst) wh = 1;
                                if (!wh) continue;
                                if ((w->op == IR_SELECT && !w->is_float)
                                    || w->op == IR_CBR)
                                    sub++;
                                else
                                    subbad = 1;
                            }
                            if (subbad || sub != raw_uses[u->dst]) {
                                bad = 1; break;
                            }
                            covered++;
                            continue;
                        }
                        if (u->op == IR_COPY && u->a == band->dst
                            && raw_uses[u->dst] >= 1) {
                            /* COPY of band: treat like band for coverage. */
                            int sub = 0, subbad = 0;
                            for (size_t wk = 0; wk < fn->insts.len; wk++) {
                                if (skip_body[wk]) continue;
                                const IRInst *w = &fn->insts.data[wk];
                                int wh = 0;
                                if (w->a == u->dst) wh = 1;
                                if (w->b == u->dst) wh = 1;
                                if (w->op == IR_SELECT && w->c == u->dst) wh = 1;
                                if (!wh) continue;
                                if ((w->op == IR_SELECT && !w->is_float)
                                    || w->op == IR_CBR
                                    || w->op == IR_EQ || w->op == IR_NE)
                                    sub++;
                                else
                                    subbad = 1;
                            }
                            if (subbad || sub != raw_uses[u->dst]) {
                                bad = 1; break;
                            }
                            covered++;
                            continue;
                        }
                        bad = 1;
                    }
                    if (bad || covered != bru) continue;
                }
                int64_t dummy = 0;
                if (ssa_const_imm_chain(fn, ssa_def, band->a, &dummy)
                    || ssa_const_imm_chain(fn, ssa_def, band->b, &dummy))
                    continue;
                int li = -1, npeel = 0, peel[6];
                IRValue mask_v = -1;
                for (int side = 0; side < 2 && li < 0; side++) {
                    IRValue sv = side ? band->b : band->a;
                    IRValue ov = side ? band->a : band->b;
                    IRValue cur = sv;
                    npeel = 0;
                    int found = 0;
                    for (int depth = 0; depth < 4 && cur >= 0 && cur < nvals_f; depth++) {
                        if (raw_uses[cur] != 1 || !value_unique_def(fn, cur)
                            || ssa_def[cur] < 0)
                            break;
                        int di = ssa_def[cur];
                        if (skip_body[di] || fused_skip[di]) break;
                        const IRInst *d = &fn->insts.data[di];
                        if (d->op == IR_COPY || d->op == IR_ZEXT) {
                            if (npeel < 6) peel[npeel++] = di;
                            cur = d->a;
                            continue;
                        }
                        if ((d->op == IR_LOAD_PTR || d->op == IR_LOAD)
                            && d->width == 1 && !d->is_volatile) {
                            if (npeel < 6) peel[npeel++] = di;
                            li = di;
                            mask_v = ov;
                            found = 1;
                        }
                        break;
                    }
                    if (!found) { li = -1; mask_v = -1; }
                }
                if (li < 0 || mask_v < 0) continue;
                /* Indexed abs32/SIB: GEP dies with the fused LOAD, so the
                 * test site must rematerialize the index (same constraint
                 * as mem_rmw). */
                fused_cmp_at[uj] = -1;
                fused_test_at[uj] = ai;
                fused_test_ld[uj] = li;
                fused_test_mask[uj] = mask_v;
                fused_inv_at[uj] = (char)inv;
                fused_skip[ai] = 1;
                for (int k = 0; k < npeel; k++)
                    fused_skip[peel[k]] = 1;
                if (cmp_skip >= 0) fused_skip[cmp_skip] = 1;
                tm_band_li[ai] = li;
                tm_band_mask[ai] = mask_v;
                tm_band_done[ai] = 1;
                if (is_sel) tm_band_last[ai] = (int)uj;
                /* Prefer rematerializing the mask at the test site so SELECT
                 * arm setup cannot reuse a dead home.  When that works, skip
                 * the sole-use SHL(1,cnt) tree here. */
                if (remat_testmem_mask(NULL, fn, ssa_def, ra, alloca_off,
                                       mask_v, REG_RDI)) {
                    if (mask_v >= 0 && mask_v < nvals_f && raw_uses[mask_v] == 1
                        && value_unique_def(fn, mask_v) && ssa_def[mask_v] >= 0
                        && !skip_body[ssa_def[mask_v]]
                        && !fused_skip[ssa_def[mask_v]]) {
                        int mi = ssa_def[mask_v];
                        fused_skip[mi] = 1;
                        needed[mask_v] = 0;
                        {
                            for (int pd = 0; pd < 4; pd++) {
                                const IRInst *md = &fn->insts.data[mi];
                                if (md->op == IR_COPY || md->op == IR_ZEXT
                                    || md->op == IR_TRUNC) {
                                    if (md->a >= 0 && md->a < nvals_f
                                        && raw_uses[md->a] == 1
                                        && ssa_def[md->a] >= 0) {
                                        mi = ssa_def[md->a];
                                        fused_skip[mi] = 1;
                                        needed[md->a] = 0;
                                        continue;
                                    }
                                }
                                break;
                            }
                            {
                                const IRInst *md = &fn->insts.data[mi];
                                int64_t bimm = 0;
                                if (md->op == IR_SHL
                                    && ssa_const_imm(fn, ssa_def, md->a, &bimm)
                                    && bimm == 1 && md->b >= 0
                                    && md->b < nvals_f) {
                                    /* Remat emits `mov $1; shl %cl` at the
                                     * test site.  Drop sole-use CONST 1 so it
                                     * is not also materialized into a dead
                                     * home (mov $1,%edi before mask setup). */
                                    skip_const_imm_chain(fn, ssa_def, fused_skip,
                                                         needed, raw_uses,
                                                         nvals_f, md->a);
                                    fused_skip_testmem_index_tree(
                                        fused_skip, needed, fn, ssa_def,
                                        raw_uses, skip_body, ra, alloca_off,
                                        nvals_f, md->b, 0);
                                }
                            }
                        }
                    }
                } else {
                    mark_reg(needed, ssa_uses_f, nvals_f, mask_v);
                }
                {
                    /* Test site rematerializes the index.  When the GEP's
                     * only consumer is this fused byte load, skip the GEP
                     * and its sole-use rematerializable index tree so we
                     * do not emit a dead lea/shr before mask setup. */
                    const IRInst *ld = &fn->insts.data[li];
                    if (ld->a >= 0 && ld->a < nvals_f) {
                        int gep_i = ssa_def[ld->a];
                        int sole = raw_uses[ld->a] == 1;
                        int remat_ok = 0;
                        IRValue af_base = -1, af_idx = -1;
                        int af_sc = 0, af_disp = 0;
                        int ptr_off = 0;
                        if (sole && gep_i >= 0 && !skip_body[gep_i]
                            && !fused_skip[gep_i]) {
                            if (fold_ptr_off(fn, ssa_def, alloca_off, ld->a,
                                             &ptr_off, 0)) {
                                remat_ok = 1;
                            } else if (local_abs_af(ir, fn, ssa_def, alloca_off,
                                                    ld->a, &af_base, &af_idx,
                                                    &af_sc, &af_disp)) {
                                remat_ok = 1;
                            } else {
                                int k = classify_ptr_addr(fn, ssa_def, alloca_off,
                                                          ld->a, &af_base, &af_idx,
                                                          &af_sc, &af_disp);
                                int af_adj = cg_real_delta(fn, gep_i, (size_t)li) == 0;
                                if (k == AF_RBP_IDX
                                    || (k != AF_NONE
                                        && (af_adj
                                            || af_disp_only_ok(fn, ssa_def, ld->a,
                                                               af_base, af_idx))))
                                    remat_ok = 1;
                            }
                            if (remat_ok && af_idx >= 0) {
                                IRValue inner = af_idx;
                                int psc = 0;
                                if (peel_sib_scale(fn, ssa_def, af_idx, &inner,
                                                   &psc))
                                    af_idx = inner;
                            }
                        }
                        if (remat_ok) {
                            fused_skip[gep_i] = 1;
                            needed[ld->a] = 0;
                            if (af_idx >= 0)
                                fused_skip_testmem_index_tree(
                                    fused_skip, needed, fn, ssa_def, raw_uses,
                                    skip_body, ra, alloca_off, nvals_f, af_idx, 0);
                        } else {
                            mark_reg(needed, ssa_uses_f, nvals_f, ld->a);
                        }
                    }
                }
            }
            free(tm_band_li);
            free(tm_band_mask);
            free(tm_band_done);
            free(tm_band_last);
        }

        /* ADDO/SUBO/MULO → CBR: keep CF/OF and jcc (skip setcc+test when
         * the overflow bit only feeds the branch).  STORE of the wrapped
         * result between arith and CBR is flag-safe; when that STORE is the
         * wrap's sole use into a frame slot, emit from ALU acc at the ovf. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj] || fused_cmp_at[uj] >= 0
                || fused_test_at[uj] >= 0)
                continue;
            if (cb->a < 0 || cb->a >= fn->next_value_id || ssa_def[cb->a] < 0)
                continue;
            if (raw_uses[cb->a] != 1) continue;
            int oi = ssa_def[cb->a];
            if (oi < 0 || skip_body[oi] || fused_skip[oi]) continue;
            const IRInst *ovf = &fn->insts.data[oi];
            if (!ir_op_with_overflow(ovf->op) || ovf->c != cb->a) continue;
            int blocked = 0;
            int wrap_si = -1, wrap_off = 0, wrap_w = 0;
            for (int k = oi + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                const IRInst *m = &fn->insts.data[k];
                if (m->op == IR_DBG_VALUE) continue;
                if ((m->op == IR_STORE_PTR || m->op == IR_STORE)
                    && m->b == ovf->dst) {
                    if (wrap_si >= 0) { blocked = 1; break; }
                    int off = 0;
                    int ok = 0;
                    if (m->op == IR_STORE && m->a >= 0 && m->a < fn->next_value_id
                        && alloca_off[m->a] != 0) {
                        off = alloca_off[m->a];
                        ok = 1;
                    } else if (m->op == IR_STORE_PTR
                               && fold_ptr_off(fn, ssa_def, alloca_off, m->a,
                                              &off, 0)) {
                        ok = 1;
                    }
                    int ww = m->width > 0 ? m->width
                             : (ovf->width > 0 ? ovf->width : 8);
                    if (!ok || (ww != 4 && ww != 8)) {
                        /* Keep keep_flags; just don't fold the store. */
                        wrap_si = -1;
                        wrap_off = 0;
                        continue;
                    }
                    wrap_si = k;
                    wrap_off = off;
                    wrap_w = ww;
                    continue;
                }
                blocked = 1;
                break;
            }
            if (blocked) continue;
            fused_ovf_at[uj] = oi;
            ovf_keep_flags[oi] = 1;
            if (wrap_si >= 0 && ovf->dst >= 0 && ovf->dst < nvals_f
                && raw_uses[ovf->dst] == 1) {
                fused_skip[wrap_si] = 1;
                ovf_wrap_off[oi] = wrap_off;
                ovf_wrap_w[oi] = wrap_w;
            }
        }
        /* Bare CBR of a sole-use frame int: cmpl $0, off(%rbp) (logic). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj] || fused_cmp_at[uj] >= 0)
                continue;
            if (cb->a < 0 || cb->a >= nvals_f || raw_uses[cb->a] != 1)
                continue;
            int li = ssa_def[cb->a];
            if (li < 0 || skip_body[li] || fused_skip[li]) continue;
            const IRInst *ld = &fn->insts.data[li];
            int loff = 0;
            if ((ld->op == IR_LOAD || ld->op == IR_LOAD_PTR) && ld->width == 4
                && fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &loff, 0))
                fused_skip[li] = 1;
        }
        /* STORE_PTR of a single-use CONST (possibly via ZEXT/SEXT/COPY)
         * into [rbp+off] or local abs32: emit mov $imm and skip materialization. */
        char *store_imm = xmalloc(ninst_f ? ninst_f : 1);
        memset(store_imm, 0, ninst_f ? ninst_f : 1);
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *st = &fn->insts.data[uj];
            if (st->op != IR_STORE_PTR || skip_body[uj] || fused_skip[uj])
                continue;
            if (st->width != 1 && st->width != 2 && st->width != 4 && st->width != 8)
                continue;
            if (value_is_float_class(fn, st->b) || value_is_ld(fn, st->b))
                continue;
            int poff = 0;
            /* addr_in_insn: frame/abs32/rip encode the address in the store
             * itself, so a sole-use pointer def can be fused_skip'd.  A
             * GP-held pointer must stay live for ensure_ptr. */
            int addr_in_insn = 0;
            if (fold_ptr_off(fn, ssa_def, alloca_off, st->a, &poff, 0)) {
                /* frame: any width 1/2/4/8 */
                addr_in_insn = 1;
            } else if (local_abs_af(ir, fn, ssa_def, alloca_off, st->a,
                                    NULL, NULL, NULL, NULL)
                       && (st->width == 1 || st->width == 4)) {
                /* abs32 imm store only for byte/int (emit_store_imm_abs32).
                 * Width 8 must keep the CONST live for a GP store. */
                addr_in_insn = 1;
            } else if (st->width == 1 || st->width == 4) {
                const char *rg = peel_gaddr_name_unique(fn, ssa_def, st->a);
                if (rg && gaddr_is_local_abs(ir, rg)) {
                    /* movl $imm, local(%rip) (bumps = 0). */
                    addr_in_insn = 1;
                } else if (peel_gaddr_tls_name_unique(fn, ssa_def, st->a)) {
                    /* TLS keeps CONST for the non-imm fs:tpoff path unless
                     * width 4 store_imm is already wired; do not claim it. */
                    continue;
                }
                /* else: GP-held pointer — movb/movl $imm, (%reg). */
            } else {
                /* Width 2/8 through a GP-held pointer.  Unique local/TLS
                 * GADDR stay on the register-value rip/tls paths (imm
                 * forms there only cover width 1/4). */
                const char *rg = peel_gaddr_name_unique(fn, ssa_def, st->a);
                if (rg && gaddr_is_local_abs(ir, rg))
                    continue;
                if (peel_gaddr_tls_name_unique(fn, ssa_def, st->a))
                    continue;
            }
            IRValue cur = st->b;
            int skip_chain[4];
            int nskip = 0;
            int64_t immv = 0;
            int found = 0;
            for (int depth = 0; depth < 4 && cur >= 0 && cur < nvals_f; depth++) {
                /* Intermediate COPY/ZEXT/SEXT/TRUNC must be sole-use so we
                 * can elide their materialization.  IR_CONST may have other
                 * uses (ALU imm / call remat); movl $imm still wins. */
                /* ssa_def keeps the last phi copy.  Folding that constant
                 * stores one predecessor's value on every path. */
                if (!value_unique_def(fn, cur)) break;
                int di = ssa_def[cur];
                if (di < 0 || skip_body[di] || fused_skip[di]) break;
                const IRInst *d = &fn->insts.data[di];
                if (d->op == IR_CONST && !d->is_float) {
                    /* Prefer the value as stored: peel ZEXT/SEXT via
                     * ssa_extended_const from the STORE operand so
                     * `unsigned x = 1` becomes movl $1, mem. */
                    if (!ssa_extended_const(fn, ssa_def, st->b, &immv))
                        immv = d->imm;
                    if (!imm_fits_i32(immv)) break;
                    /* Truncate to store width so a sign-extended fill
                     * does not claim a value that does not fit the slot. */
                    if (st->width > 0 && st->width < 8) {
                        int bits = st->width * 8;
                        uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1);
                        immv = (int64_t)((uint64_t)immv & mask);
                        if (st->width == 4) immv = (int64_t)(int32_t)immv;
                        else if (st->width == 2) immv = (int64_t)(int16_t)immv;
                        else if (st->width == 1) immv = (int64_t)(int8_t)immv;
                    }
                    if (!imm_fits_i32(immv)) break;
                    /* Only elide CONST materialization when this store is
                     * its sole use; otherwise other users still need it. */
                    if (ssa_uses_f[cur] == 1)
                        skip_chain[nskip++] = di;
                    found = 1;
                    break;
                }
                if (ssa_uses_f[cur] != 1) break;
                /* COPY / ZEXT / SEXT / TRUNC: unsigned `x = 1` is often
                 * CONST (wide) + TRUNC to the store width.  The stored
                 * bits are the low st->width bytes of the constant, which
                 * the truncate-to-store-width step below preserves. */
                if ((d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                     || d->op == IR_TRUNC)
                    && d->a >= 0) {
                    skip_chain[nskip++] = di;
                    cur = d->a;
                    continue;
                }
                break;
            }
            if (!found) continue;
            /* nskip may be 0 when the STORE uses a multi-use CONST directly
             * (other users keep it alive; movl $imm still applies). */
            store_imm[uj] = 1;
            for (int k = 0; k < nskip; k++)
                fused_skip[skip_chain[k]] = 1;
            /* Only elide the pointer when its address is baked into the
             * store insn.  GP-held *(reg) still needs ensure_ptr. */
            if (addr_in_insn && st->a >= 0 && st->a < nvals_f
                && ssa_def[st->a] >= 0 && raw_uses[st->a] <= 1)
                fused_skip[ssa_def[st->a]] = 1;
            (void)poff;
        }
        /* Sole-use CONST embedded as ALU/shift imm: drop materialization
         * (chacha &st[i+k] was `mov $k; mov i; add $k`). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            const IRInst *ad = &fn->insts.data[uj];
            int comm = 0;
            if (ad->op == IR_ADD || ad->op == IR_BAND || ad->op == IR_BOR
                || ad->op == IR_BXOR || ad->op == IR_MUL)
                comm = 1;
            else if (ad->op == IR_SUB || ad->op == IR_SHL || ad->op == IR_SHR
                     || ad->op == IR_ROL)
                comm = 0;
            else
                continue;
            /* isel_arith embeds at most one operand as $imm (b preferred).
             * Skipping both sides of `0xcdef1234 & 0xffffffff` (bitfield
             * insert) left the value register undefined (pr930126). */
            int skipped_imm = 0;
            for (int side = 0; side < (comm ? 2 : 1) && !skipped_imm; side++) {
                IRValue cv = side ? ad->a : ad->b;
                if (cv < 0 || cv >= nvals_f || raw_uses[cv] != 1
                    || !value_unique_def(fn, cv) || ssa_def[cv] < 0)
                    continue;
                int64_t imm = 0;
                int bitwise = (ad->op == IR_BAND || ad->op == IR_BOR
                               || ad->op == IR_BXOR);
                int shift = (ad->op == IR_SHL || ad->op == IR_SHR
                             || ad->op == IR_ROL);
                if (bitwise || shift) {
                    if (!ssa_const_imm_chain(fn, ssa_def, cv, &imm)) continue;
                } else if (!ssa_const_imm(fn, ssa_def, cv, &imm)) {
                    continue;
                }
                /* Only i32 immediates: bitwise_u32 consts (e.g. 0x80808080)
                 * are fine for and/or/xor $imm,r but mem-RMW still falls
                 * back to a register form — skipping the CONST then leaves
                 * that register undefined (pr63843). */
                int ok = imm_fits_i32(imm);
                if (bitwise)
                    ok = ok || imm_fits_bitwise_u32(imm);
                if ((ad->op == IR_SHL || ad->op == IR_SHR || ad->op == IR_ROL)
                    && (imm < 0 || imm >= 64))
                    ok = 0;
                if (!ok) continue;
                skip_const_imm_chain(fn, ssa_def, fused_skip, needed, raw_uses, nvals_f, cv);
                skipped_imm = 1;
            }
        }
        /* ZEXT(TRUNC(x)) sole-use: skip both only when x's high bits are
         * already clear (sieve `(unsigned char)(1u<<k)`).  A plain TRUNC
         * of an arbitrary value still needs movzx (narrow). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj] || mask_nop[uj]) continue;
            const IRInst *zx = &fn->insts.data[uj];
            if (zx->op != IR_ZEXT || zx->a < 0 || zx->a >= nvals_f) continue;
            if (raw_uses[zx->a] != 1 || ssa_def[zx->a] < 0) continue;
            int ti = ssa_def[zx->a];
            if (skip_body[ti] || fused_skip[ti] || mask_nop[ti]) continue;
            const IRInst *tr = &fn->insts.data[ti];
            if (tr->op != IR_TRUNC || tr->width != (int)zx->imm) continue;
            int tw = tr->width;
            if (tw != 1 && tw != 2) continue;
            IRValue cur = tr->a;
            int safe = 0;
            for (int depth = 0; depth < 6 && cur >= 0 && cur < nvals_f
                 && ssa_def[cur] >= 0; depth++) {
                const IRInst *s = &fn->insts.data[ssa_def[cur]];
                if (s->op == IR_COPY) {
                    cur = s->a;
                    continue;
                }
                int64_t ca = 0, lim = (tw == 1) ? 0xff : 0xffff;
                if (s->op == IR_SHL && ssa_const_imm(fn, ssa_def, s->a, &ca)
                    && ca == 1) {
                    /* 1u<<k fits in a byte when k is const <8 or (x&7). */
                    int64_t csh = 0;
                    if (ssa_const_imm(fn, ssa_def, s->b, &csh)
                        && csh >= 0 && csh < tw * 8)
                        safe = 1;
                    else {
                        IRValue sh = s->b;
                        for (int d2 = 0; d2 < 4 && sh >= 0 && sh < nvals_f
                             && ssa_def[sh] >= 0; d2++) {
                            const IRInst *h = &fn->insts.data[ssa_def[sh]];
                            if (h->op == IR_COPY || h->op == IR_ZEXT
                                || h->op == IR_TRUNC) {
                                sh = h->a;
                                continue;
                            }
                            int64_t mask = 0;
                            if (h->op == IR_BAND
                                && (ssa_extended_const(fn, ssa_def, h->b, &mask)
                                    || ssa_extended_const(fn, ssa_def, h->a,
                                                          &mask))
                                && mask >= 0 && mask < (1 << (tw * 8)))
                                safe = 1;
                            break;
                        }
                    }
                } else if (s->op == IR_BAND) {
                    int64_t mask = 0;
                    if (ssa_extended_const(fn, ssa_def, s->b, &mask)
                        || ssa_extended_const(fn, ssa_def, s->a, &mask)) {
                        if (mask >= 0 && mask <= lim) safe = 1;
                    }
                }
                break;
            }
            if (!safe) continue;
            mask_nop[uj] = 1;
            mask_nop[ti] = 1;
        }
        /* Sole-use ZEXT after unsigned TRUNC of the same narrow width:
         * TRUNC's mask_to_width already emitted movzx; a second identical
         * movzx is a no-op (opt_test_mem_byte fill: `(unsigned char)i`).
         * Leave ZEXT alone when TRUNC is already mask_nop (neither would
         * clear high bits).  Signed TRUNC uses movsx — do not nop ZEXT. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj] || mask_nop[uj]) continue;
            const IRInst *zx = &fn->insts.data[uj];
            if (zx->op != IR_ZEXT || zx->a < 0 || zx->a >= nvals_f) continue;
            if (raw_uses[zx->a] != 1 || ssa_def[zx->a] < 0) continue;
            int ti = ssa_def[zx->a];
            if (skip_body[ti] || fused_skip[ti] || mask_nop[ti]) continue;
            const IRInst *tr = &fn->insts.data[ti];
            if (tr->op != IR_TRUNC || tr->width != (int)zx->imm) continue;
            if (tr->width != 1 && tr->width != 2) continue;
            if (!tr->is_unsigned) continue;
            mask_nop[uj] = 1;
        }
        /* Narrow store sole-use: TRUNC/ZEXT/SEXT can omit re-extend (still
         * copy into dst so the store reads it).  Width-4 ZEXT/unsigned TRUNC
         * after a 32-bit LOAD/ALU is also a no-op movl (narrow / gcc -O0). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *st = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (st->op != IR_STORE_PTR && st->op != IR_STORE) continue;
            if (st->width != 1 && st->width != 2) continue;
            if (st->b < 0 || st->b >= nvals_f || raw_uses[st->b] != 1)
                continue;
            IRValue cur = st->b;
            for (int depth = 0; depth < 4 && cur >= 0 && cur < nvals_f;
                 depth++) {
                if (raw_uses[cur] != 1 || ssa_def[cur] < 0) break;
                int di = ssa_def[cur];
                if (skip_body[di] || fused_skip[di]) break;
                const IRInst *d = &fn->insts.data[di];
                if (d->op == IR_COPY) {
                    cur = d->a;
                    continue;
                }
                if (d->op == IR_TRUNC && d->width == st->width) {
                    mask_nop[di] = 1;
                    break;
                }
                if ((d->op == IR_ZEXT || d->op == IR_SEXT)
                    && (int)d->imm == st->width) {
                    mask_nop[di] = 1;
                    break;
                }
                break;
            }
        }
        /* SEXT/signed-TRUNC of (x & nonneg_mask): no movsxd (bitfield). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj] || mask_nop[uj]) continue;
            const IRInst *d = &fn->insts.data[uj];
            if (d->op != IR_SEXT && !(d->op == IR_TRUNC && !d->is_unsigned))
                continue;
            int src_w = (d->op == IR_SEXT) ? (int)d->imm : d->width;
            if (src_w != 4 || d->a < 0 || d->a >= nvals_f) continue;
            IRValue cur = d->a;
            for (int depth = 0; depth < 6 && cur >= 0 && cur < nvals_f
                 && ssa_def[cur] >= 0; depth++) {
                const IRInst *s = &fn->insts.data[ssa_def[cur]];
                if (s->op == IR_COPY || s->op == IR_ZEXT || s->op == IR_TRUNC) {
                    cur = s->a;
                    continue;
                }
                if (s->op != IR_BAND) break;
                int64_t imm = 0;
                IRValue mv = -1;
                if (s->b >= 0) mv = s->b;
                for (int side = 0; side < 2; side++) {
                    IRValue cand = side ? s->a : s->b;
                    int64_t raw = 0;
                    IRValue v = cand;
                    for (int k = 0; k < 4 && v >= 0 && v < nvals_f
                         && ssa_def[v] >= 0; k++) {
                        const IRInst *c = &fn->insts.data[ssa_def[v]];
                        if (c->op == IR_CONST && !c->is_float) {
                            raw = c->imm;
                            if (raw >= 0 && (imm_fits_i32(raw)
                                             || imm_fits_bitwise_u32(raw))
                                && (raw & 0x80000000u) == 0)
                                mask_nop[uj] = 1;
                            break;
                        }
                        if (c->op == IR_COPY || c->op == IR_ZEXT
                            || c->op == IR_TRUNC) {
                            v = c->a;
                            continue;
                        }
                        break;
                    }
                    if (mask_nop[uj]) break;
                }
                (void)imm; (void)mv;
                break;
            }
        }
        /* Width-4 ZEXT after a real 32-bit ALU def: that isel emits a
         * 32-bit op (and/add/…), which zero-extends the GP home.  Safe to
         * nop the ZEXT when coalesced onto the same home (pun i&3 index);
         * unlike the withdrawn blanket rule, require an ALU def that is
         * still emitted (not fused_skip / mask_nop). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj] || mask_nop[uj]) continue;
            const IRInst *zx = &fn->insts.data[uj];
            if (zx->op != IR_ZEXT || (int)zx->imm != 4) continue;
            if (zx->a < 0 || zx->a >= nvals_f || ssa_def[zx->a] < 0) continue;
            if (!value_unique_def(fn, zx->a)) continue;
            int di = ssa_def[zx->a];
            if (skip_body[di] || fused_skip[di] || mask_nop[di]) continue;
            const IRInst *ad = &fn->insts.data[di];
            if (ad->width != 4 || ad->is_float) continue;
            /* Only bitwise: 32-bit and/or/xor clearly clears high bits.
             * Broader ALU ZEXT-nop + affinity regressed sync CS count. */
            if (ad->op != IR_BAND && ad->op != IR_BOR && ad->op != IR_BXOR)
                continue;
            mask_nop[uj] = 1;
        }
        /* Width-4 unsigned ZEXT/TRUNC-as-nop after 32-bit LOAD/ALU was
         * removed: a width-4 IR producer does not guarantee the GP home is
         * already zero-extended (e.g. prior SEXT/movsxd), and skipping
         * mask_to_width left high bits set (fuzz seed 167 g6). */
        /* Demanded low bytes: narrow ZEXT / unsigned TRUNC are nops when
         * every later use only reads bits the source already has in place
         * (opt_test_mem_byte fill: `(unsigned char)(0xa5u ^ (unsigned char)i)`
         * is byte xor + byte store — gcc keeps no movzx).  Width-4 ZEXT is
         * intentionally not covered (fuzz seed 167). */
        {
            int *dem = xmalloc((size_t)nvals_f * sizeof(int));
            memset(dem, 0, (size_t)nvals_f * sizeof(int));
            for (int pass = 0; pass < 8; pass++) {
                int changed = 0;
                for (size_t uj = 0; uj < fn->insts.len; uj++) {
                    if (skip_body[uj] || fused_skip[uj]) continue;
                    const IRInst *in = &fn->insts.data[uj];
                    switch (in->op) {
                    case IR_COPY:
                        if (in->a >= 0 && in->a < nvals_f && in->dst >= 0
                            && in->dst < nvals_f && dem[in->dst] > dem[in->a]) {
                            dem[in->a] = dem[in->dst];
                            changed = 1;
                        }
                        break;
                    case IR_TRUNC:
                        if (in->a >= 0 && in->a < nvals_f && in->dst >= 0
                            && in->dst < nvals_f) {
                            int need = dem[in->dst];
                            if (need > in->width) need = in->width;
                            if (need > dem[in->a]) {
                                dem[in->a] = need;
                                changed = 1;
                            }
                        }
                        break;
                    case IR_ZEXT:
                        if (in->a >= 0 && in->a < nvals_f && in->dst >= 0
                            && in->dst < nvals_f) {
                            int src_w = (int)in->imm;
                            int need = dem[in->dst];
                            if (need > src_w) need = src_w;
                            if (need > dem[in->a]) {
                                dem[in->a] = need;
                                changed = 1;
                            }
                        }
                        break;
                    case IR_BAND:
                    case IR_BOR:
                    case IR_BXOR:
                        if (in->dst >= 0 && in->dst < nvals_f && dem[in->dst] > 0) {
                            int need = dem[in->dst];
                            if (in->a >= 0 && in->a < nvals_f && need > dem[in->a]) {
                                dem[in->a] = need;
                                changed = 1;
                            }
                            if (in->b >= 0 && in->b < nvals_f && need > dem[in->b]) {
                                dem[in->b] = need;
                                changed = 1;
                            }
                        }
                        break;
                    case IR_STORE:
                    case IR_STORE_PTR:
                        if (in->b >= 0 && in->b < nvals_f) {
                            int need = in->width > 0 ? in->width : 8;
                            if (need > dem[in->b]) {
                                dem[in->b] = need;
                                changed = 1;
                            }
                        }
                        if (in->a >= 0 && in->a < nvals_f && dem[in->a] < 8) {
                            dem[in->a] = 8;
                            changed = 1;
                        }
                        break;
                    case IR_CBR:
                        /* a = cond; imm/b are label ids, not SSA values. */
                        if (in->a >= 0 && in->a < nvals_f && dem[in->a] < 8) {
                            dem[in->a] = 8;
                            changed = 1;
                        }
                        break;
                    case IR_BR_TABLE:
                        /* a = index; call_args[] are label ids. */
                        if (in->a >= 0 && in->a < nvals_f && dem[in->a] < 8) {
                            dem[in->a] = 8;
                            changed = 1;
                        }
                        break;
                    case IR_DBG_VALUE:
                    case IR_LABEL:
                    case IR_BR:
                    case IR_CONST:
                        break;
                    default: {
                        IRValue ops[4];
                        int nop = 0;
                        if (in->a >= 0) ops[nop++] = in->a;
                        if (in->b >= 0) ops[nop++] = in->b;
                        if (in->c >= 0) ops[nop++] = in->c;
                        if (in->d >= 0) ops[nop++] = in->d;
                        if (in->op == IR_CALL && in->call_args) {
                            for (int ai = 0; ai < in->call_nargs; ai++) {
                                IRValue av = in->call_args[ai];
                                if (av >= 0 && av < nvals_f && dem[av] < 8) {
                                    dem[av] = 8;
                                    changed = 1;
                                }
                            }
                        }
                        if (in->op == IR_CALL && in->call_callee >= 0
                            && in->call_callee < nvals_f
                            && dem[in->call_callee] < 8) {
                            dem[in->call_callee] = 8;
                            changed = 1;
                        }
                        for (int k = 0; k < nop; k++) {
                            if (ops[k] >= 0 && ops[k] < nvals_f
                                && dem[ops[k]] < 8) {
                                dem[ops[k]] = 8;
                                changed = 1;
                            }
                        }
                        break;
                    }
                    }
                }
                if (!changed) break;
            }
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                if (skip_body[uj] || fused_skip[uj] || mask_nop[uj]) continue;
                const IRInst *ex = &fn->insts.data[uj];
                if (ex->dst < 0 || ex->dst >= nvals_f || dem[ex->dst] <= 0)
                    continue;
                if (ex->op == IR_ZEXT) {
                    int src_w = (int)ex->imm;
                    if ((src_w == 1 || src_w == 2) && dem[ex->dst] <= src_w)
                        mask_nop[uj] = 1;
                } else if (ex->op == IR_TRUNC && ex->is_unsigned) {
                    if ((ex->width == 1 || ex->width == 2)
                        && dem[ex->dst] <= ex->width)
                        mask_nop[uj] = 1;
                }
            }
            free(dem);
        }
        /* x = x + imm / x = x ^ y into a folded stack slot → addl/xorl mem. */
        char *mem_rmw = xmalloc(ninst_f ? ninst_f : 1);
        memset(mem_rmw, 0, ninst_f ? ninst_f : 1);
        int32_t *mem_rmw_imm = xmalloc((ninst_f ? ninst_f : 1) * sizeof(int32_t));
        memset(mem_rmw_imm, 0, (ninst_f ? ninst_f : 1) * sizeof(int32_t));
        const char **mem_rmw_gname = xmalloc((ninst_f ? ninst_f : 1) * sizeof(char *));
        memset(mem_rmw_gname, 0, (ninst_f ? ninst_f : 1) * sizeof(char *));
        IRValue *mem_rmw_idx = xmalloc((ninst_f ? ninst_f : 1) * sizeof(IRValue));
        int *mem_rmw_sc = xmalloc((ninst_f ? ninst_f : 1) * sizeof(int));
        int *mem_rmw_disp = xmalloc((ninst_f ? ninst_f : 1) * sizeof(int));
        for (size_t uj = 0; uj < (ninst_f ? ninst_f : 1); uj++) {
            mem_rmw_idx[uj] = -1;
            mem_rmw_sc[uj] = 0;
            mem_rmw_disp[uj] = 0;
        }
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *st = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (st->op == IR_STORE_PTR && store_imm[uj]) continue;
            if (st->op != IR_STORE_PTR && st->op != IR_STORE) continue;
            /* Width 4: addl/andl mem.  Width 2: addw/xorw.  Width 1: andb/orb
             * for bit clears (sieve bits[0] &= ~3, bitfields).  Indexed
             * abs32 covers clear_prime: andb %reg, bits(,%idx,1).  Indexed
             * frame covers union byte lanes: addb %reg, disp(%rbp,%idx,1). */
            if (st->width != 4 && st->width != 2 && st->width != 1
                && st->width != 8) continue;
            int poff = 0;
            const char *st_gname = NULL;
            IRValue st_idx = -1;
            int st_sc = 0, st_disp = 0;
            if (st->op == IR_STORE) {
                if (st->a < 0 || st->a >= nvals_f || alloca_off[st->a] == 0)
                    continue;
                poff = alloca_off[st->a];
            } else if (fold_ptr_off(fn, ssa_def, alloca_off, st->a, &poff, 0)) {
                /* frame slot */
            } else {
                IRValue sab = -1, sbase = -1;
                int k = classify_ptr_addr(fn, ssa_def, alloca_off, st->a,
                                          &sbase, &st_idx, &st_sc, &st_disp);
                if (k == AF_RBP_IDX && st_idx >= 0) {
                    /* Indexed frame: [rbp+idx*scale+disp] (union byte lanes). */
                    poff = 0;
                    st_gname = NULL;
                } else if (local_abs_af(ir, fn, ssa_def, alloca_off, st->a,
                                 &sab, &st_idx, &st_sc, &st_disp)) {
                    st_gname = peel_gaddr_name(fn, ssa_def, sab);
                    if (!st_gname || !gaddr_is_local_abs(ir, st_gname))
                        continue;
                    poff = 0;
                } else {
                    st_gname = peel_gaddr_name_unique(fn, ssa_def, st->a);
                    if (!st_gname || !gaddr_is_local_abs(ir, st_gname))
                        continue;
                    poff = 0; /* sentinel: match by gname */
                    st_idx = -1;
                }
            }
            /* Indexed abs32 STORE_PTR: byte RMW.  Indexed frame SIB: byte
             * only for now (pun / union lane updates).  Wider trees stay
             * load/op/store so homes are not left dead. */
            if (st_gname && st_idx >= 0 && st->width != 1) continue;
            if (!st_gname && st_idx >= 0 && st->width != 1) continue;
            if (st->b < 0 || st->b >= nvals_f || ssa_def[st->b] < 0
                || raw_uses[st->b] != 1 || !value_unique_def(fn, st->b))
                continue;
            /* Peel sole-use TRUNC/COPY so `movb (andb …)` matches byte
             * RMW after a widened BAND (sieve bits[0] &= ~3). */
            IRValue alu_v = st->b;
            int trunc_skip[4];
            int ntrunc = 0;
            for (int depth = 0; depth < 4 && alu_v >= 0 && alu_v < nvals_f;
                 depth++) {
                if (raw_uses[alu_v] != 1 || !value_unique_def(fn, alu_v)
                    || ssa_def[alu_v] < 0)
                    break;
                int di = ssa_def[alu_v];
                if (skip_body[di] || fused_skip[di]) break;
                const IRInst *d = &fn->insts.data[di];
                if (d->op == IR_TRUNC || d->op == IR_COPY) {
                    trunc_skip[ntrunc++] = di;
                    alu_v = d->a;
                    continue;
                }
                break;
            }
            if (alu_v < 0 || alu_v >= nvals_f || ssa_def[alu_v] < 0
                || raw_uses[alu_v] != 1 || !value_unique_def(fn, alu_v))
                continue;
            int ai = ssa_def[alu_v];
            if (skip_body[ai] || fused_skip[ai]) continue;
            const IRInst *ad = &fn->insts.data[ai];
            int ext = -1, rop = -1;
            int commutative = 1;
            if (ad->op == IR_ADD) { ext = 0; rop = 0x01; }
            else if (ad->op == IR_BXOR) { ext = 6; rop = 0x31; }
            else if (ad->op == IR_BAND) { ext = 4; rop = 0x21; }
            else if (ad->op == IR_BOR) { ext = 1; rop = 0x09; }
            else if (ad->op == IR_SUB) { ext = 5; rop = 0x29; commutative = 0; }
            else continue;
            /* Find which operand is a load of the same stack slot
             * (optionally widened by ZEXT/SEXT/COPY).
             * For SUB, only x = x - y (load must be LHS); x = c - x is not
             * expressible as subl c, [x]. */
            IRValue other = -1;
            int li = -1;
            int peel_skip[4];
            int npeel = 0;
            for (int side = 0; side < 2; side++) {
                if (!commutative && side != 0) break;
                IRValue cand = side ? ad->b : ad->a;
                IRValue oth = side ? ad->a : ad->b;
                npeel = 0;
                int lj = -1;
                int loff = 0;
                for (int depth = 0; depth < 4 && cand >= 0 && cand < nvals_f;
                     depth++) {
                    if (raw_uses[cand] != 1 || ssa_def[cand] < 0) break;
                    int di = ssa_def[cand];
                    if (skip_body[di] || fused_skip[di]) break;
                    const IRInst *d = &fn->insts.data[di];
                    if (d->op == IR_LOAD_PTR) {
                        if (st_gname && st_idx >= 0) {
                            /* Indexed abs32: same pointer SSA, or same
                             * local-abs (gname + equiv idx, scale, disp). */
                            if (d->a == st->a) {
                                loff = 0;
                            } else {
                                IRValue lb = -1, li = -1;
                                int lsc = 0, ldisp = 0;
                                if (!local_abs_af(ir, fn, ssa_def, alloca_off,
                                                  d->a, &lb, &li, &lsc, &ldisp))
                                    break;
                                const char *lg = peel_gaddr_name(fn, ssa_def, lb);
                                if (!lg || strcmp(lg, st_gname) != 0
                                    || lsc != st_sc || ldisp != st_disp
                                    || !abs32_idx_equiv(fn, ssa_def, alloca_off,
                                                        li, st_idx, 0))
                                    break;
                                loff = 0;
                            }
                        } else if (st_gname) {
                            const char *lg = peel_gaddr_name_unique(
                                fn, ssa_def, d->a);
                            if (!lg || strcmp(lg, st_gname) != 0) break;
                            loff = 0;
                        } else if (st_idx >= 0) {
                            /* Indexed frame: same pointer, or same
                             * [rbp+idx*sc+disp] shape. */
                            if (d->a == st->a) {
                                loff = 0;
                            } else {
                                IRValue lb = -1, li = -1;
                                int lsc = 0, ldisp = 0;
                                int lk = classify_ptr_addr(fn, ssa_def,
                                                           alloca_off, d->a,
                                                           &lb, &li, &lsc,
                                                           &ldisp);
                                if (lk != AF_RBP_IDX || lsc != st_sc
                                    || ldisp != st_disp
                                    || !abs32_idx_equiv(fn, ssa_def, alloca_off,
                                                        li, st_idx, 0))
                                    break;
                                loff = 0;
                            }
                        } else if (!fold_ptr_off(fn, ssa_def, alloca_off, d->a,
                                                 &loff, 0)) {
                            break;
                        }
                        lj = di;
                        break;
                    }
                    if (!st_gname && d->op == IR_LOAD && d->a >= 0
                        && d->a < nvals_f && alloca_off[d->a] != 0) {
                        loff = alloca_off[d->a];
                        lj = di;
                        break;
                    }
                    if (d->op == IR_ZEXT || d->op == IR_SEXT || d->op == IR_COPY) {
                        peel_skip[npeel++] = di;
                        cand = d->a;
                        continue;
                    }
                    break;
                }
                if (lj < 0) continue;
                if (fn->insts.data[lj].width > 0
                    && fn->insts.data[lj].width != st->width)
                    continue;
                if (st_gname) {
                    /* gname already matched above */
                } else if (loff != poff) {
                    continue;
                }
                other = oth;
                li = lj;
                break;
            }
            if (li < 0 || other < 0) continue;
            /* Width 8 is addq/subq $imm on frame slots only; RIP-relative and
             * reg-form emitters remain 32-bit. */
            if (st->width == 8) {
                int dirty = 0;
                if (st_gname || (ad->op != IR_ADD && ad->op != IR_SUB))
                    continue;
                if (ad->width != 8)
                    continue;
                if (li < 0 || li >= (int)uj || ai < li || ai >= (int)uj)
                    continue;
                if (st->is_volatile || fn->insts.data[li].is_volatile)
                    continue;
                for (int k = li + 1; k < (int)uj; k++) {
                    IROpcode kop;
                    if (skip_body[k] || fused_skip[k]) continue;
                    if (fn->insts.data[k].is_volatile) { dirty = 1; break; }
                    kop = fn->insts.data[k].op;
                    if (kop == IR_CONST || kop == IR_COPY || kop == IR_ZEXT
                        || kop == IR_SEXT || kop == IR_TRUNC || kop == IR_ADD
                        || kop == IR_SUB || kop == IR_ADDR
                        || kop == IR_DBG_VALUE)
                        continue;
                    dirty = 1;
                    break;
                }
                if (dirty) continue;
            }
            /* Indexed abs32 RMW needs a rematable index: the GEP dies
             * at the folded address, so ensure_index would see a stale
             * home (mat[i*N+j]). */
            if (st_gname && st_idx >= 0
                && !can_remat_rmw_operand(fn, ssa_def, ra, alloca_off, st_idx))
                continue;
            int64_t immv = 0;
            IRValue imm_src = other;
            int got_imm = 0;
            /* Phi-elim gives several defs of the same id; ssa_def keeps the
             * last, so an imm peel would pick one branch (pr42721). */
            if (!value_unique_def(fn, other))
                imm_src = -1;
            /* Bitwise: follow COPY/ZEXT/TRUNC to a literal so
             * `x |= 128u` / `nStyle |= 65536` become orl $imm, mem.
             * The earlier sole-use CONST skip already walks that chain;
             * without this peel, RMW falls back to a register form and
             * the skipped CONST leaves that register undefined. */
            else if ((ad->op == IR_BAND || ad->op == IR_BOR || ad->op == IR_BXOR)
                     && ssa_const_imm_chain(fn, ssa_def, other, &immv)) {
                got_imm = 1;
            } else {
                int ext_ops[3];
                int ext_w[3];
                int next_ops = 0;
                for (int depth = 0; imm_src >= 0 && imm_src < nvals_f && depth < 3;
                     depth++) {
                    if (!value_unique_def(fn, imm_src)) { imm_src = -1; break; }
                    if (ssa_const_imm(fn, ssa_def, imm_src, &immv)) {
                        got_imm = 1;
                        break;
                    }
                    if (ssa_def[imm_src] < 0) { imm_src = -1; break; }
                    const IRInst *d = &fn->insts.data[ssa_def[imm_src]];
                    if (d->op != IR_ZEXT && d->op != IR_SEXT && d->op != IR_COPY)
                        { imm_src = -1; break; }
                    if (st->width == 8 && (d->op == IR_ZEXT || d->op == IR_SEXT)) {
                        int sw = 0;
                        if (d->a >= 0 && d->a < nvals_f && ssa_def[d->a] >= 0)
                            sw = fn->insts.data[ssa_def[d->a]].width;
                        ext_ops[next_ops] = (int)d->op;
                        ext_w[next_ops] = sw;
                        next_ops++;
                    }
                    imm_src = d->a;
                }
                if (got_imm && st->width == 8) {
                    for (int ei = next_ops - 1; ei >= 0; ei--) {
                        int sw = ext_w[ei];
                        if (ext_ops[ei] == (int)IR_ZEXT) {
                            if (sw == 1) immv = (int64_t)(uint8_t)immv;
                            else if (sw == 2) immv = (int64_t)(uint16_t)immv;
                            else if (sw == 4) immv = (int64_t)(uint32_t)immv;
                            else if (sw != 8) { got_imm = 0; break; }
                        } else if (ext_ops[ei] == (int)IR_SEXT) {
                            if (sw == 1) immv = (int64_t)(int8_t)immv;
                            else if (sw == 2) immv = (int64_t)(int16_t)immv;
                            else if (sw == 4) immv = (int64_t)(int32_t)immv;
                            else if (sw != 8) { got_imm = 0; break; }
                        }
                    }
                }
            }
            /* Imm form: embed the constant even if the CONST SSA is shared.
             * Bitwise u32 masks (0xfffffffc) miss imm_fits_i32; byte RMW
             * only needs the low 8 bits anyway. */
            int imm_ok = got_imm && (imm_fits_i32(immv)
                || ((ad->op == IR_BAND || ad->op == IR_BOR || ad->op == IR_BXOR)
                    && imm_fits_bitwise_u32(immv))
                || (st->width == 1 && immv == (int64_t)(uint32_t)immv));
            if (imm_ok) {
                if (st->width == 1)
                    immv = (int64_t)(int8_t)(uint32_t)immv;
                else if (st->width == 2)
                    immv = (int64_t)(int16_t)immv;
                else if (!imm_fits_i32(immv) && imm_fits_bitwise_u32(immv))
                    immv = (int64_t)(int32_t)(uint32_t)immv;
                mem_rmw[uj] = (char)(1 + ext); /* 1..7 = imm form */
                mem_rmw_imm[uj] = (int32_t)immv;
                mem_rmw_gname[uj] = st_gname;
                mem_rmw_idx[uj] = st_idx;
                mem_rmw_sc[uj] = st_sc;
                mem_rmw_disp[uj] = st_disp;
                fused_skip[ai] = 1;
                fused_skip[li] = 1;
                for (int k = 0; k < npeel; k++)
                    fused_skip[peel_skip[k]] = 1;
                for (int k = 0; k < ntrunc; k++)
                    fused_skip[trunc_skip[k]] = 1;
                /* Skip a private const / ext chain; stop before any shared SSA. */
                for (IRValue c = other; c >= 0 && c < nvals_f; ) {
                    if (raw_uses[c] != 1 || !value_unique_def(fn, c)) break;
                    int ci = ssa_def[c];
                    if (ci < 0 || fused_skip[ci]) break;
                    const IRInst *d = &fn->insts.data[ci];
                    if (d->op == IR_CONST) {
                        fused_skip[ci] = 1;
                        needed[c] = 0;
                        break;
                    }
                    if (d->op != IR_ZEXT && d->op != IR_SEXT
                        && d->op != IR_COPY && d->op != IR_TRUNC)
                        break;
                    fused_skip[ci] = 1;
                    needed[c] = 0;
                    c = d->a;
                }
                /* Only skip a STORE_PTR address ADDR; IR_STORE's a is the
                 * alloca itself and must stay.  Rip/indexed RMW: load+store
                 * share the address (2 uses) — skip it too. */
                {
                    int auses = (st_gname || st_idx >= 0) ? 2 : 1;
                    if (st->op == IR_STORE_PTR && st->a >= 0 && st->a < nvals_f
                        && ssa_def[st->a] >= 0
                        && raw_uses[st->a] <= auses)
                        fused_skip[ssa_def[st->a]] = 1;
                    if (fn->insts.data[li].op == IR_LOAD_PTR
                        && fn->insts.data[li].a >= 0
                        && fn->insts.data[li].a < nvals_f
                        && ssa_def[fn->insts.data[li].a] >= 0
                        && raw_uses[fn->insts.data[li].a] <= auses)
                        fused_skip[ssa_def[fn->insts.data[li].a]] = 1;
                }
                if (st_idx >= 0)
                    mark_reg(needed, ssa_uses_f, nvals_f, st_idx);
            } else if (st->width != 8 && raw_uses[other] >= 1 && commutative) {
                /* reg form: addl/xorl %reg, mem.  Keep SUB as load/op/store.
                 * Byte RMW only needs the low byte: peel sole-use
                 * COPY/ZEXT/TRUNC so the operand is the live IV / ALU home
                 * (gcc xor %cl, mem vs mov %r11,%rdi; xor %dil, mem). */
                if (st->width == 1) {
                    IRValue cur = other;
                    for (int depth = 0; depth < 6 && cur >= 0 && cur < nvals_f;
                         depth++) {
                        if (raw_uses[cur] != 1 || !value_unique_def(fn, cur)
                            || ssa_def[cur] < 0)
                            break;
                        int ci = ssa_def[cur];
                        if (skip_body[ci] || fused_skip[ci]) break;
                        const IRInst *d = &fn->insts.data[ci];
                        if (d->op == IR_COPY || d->op == IR_ZEXT
                            || d->op == IR_SEXT || d->op == IR_TRUNC) {
                            fused_skip[ci] = 1;
                            needed[cur] = 0;
                            cur = d->a;
                            continue;
                        }
                        /* x&0xff / movzbl: byte RMW only needs %xl of x. */
                        if (d->op == IR_BAND) {
                            int64_t mask = 0;
                            IRValue base = -1;
                            if (ssa_const_imm(fn, ssa_def, d->b, &mask))
                                base = d->a;
                            else if (ssa_const_imm(fn, ssa_def, d->a, &mask))
                                base = d->b;
                            if (base >= 0 && mask == 0xff) {
                                fused_skip[ci] = 1;
                                needed[cur] = 0;
                                cur = base;
                                continue;
                            }
                        }
                        break;
                    }
                    if (cur >= 0) other = cur;
                }
                /* reg form: addl/xorl %reg, mem.  Keep SUB as load/op/store. */
                mem_rmw[uj] = (char)(10 + (rop & 0x3f)); /* mark reg form */
                mem_rmw_imm[uj] = other; /* reuse as IRValue */
                mem_rmw_gname[uj] = st_gname;
                mem_rmw_idx[uj] = st_idx;
                mem_rmw_sc[uj] = st_sc;
                mem_rmw_disp[uj] = st_disp;
                fused_skip[ai] = 1;
                fused_skip[li] = 1;
                for (int k = 0; k < npeel; k++)
                    fused_skip[peel_skip[k]] = 1;
                for (int k = 0; k < ntrunc; k++)
                    fused_skip[trunc_skip[k]] = 1;
                {
                    int auses = (st_gname || st_idx >= 0) ? 2 : 1;
                    if (st->op == IR_STORE_PTR && st->a >= 0 && st->a < nvals_f
                        && ssa_def[st->a] >= 0
                        && raw_uses[st->a] <= auses)
                        fused_skip[ssa_def[st->a]] = 1;
                    if (fn->insts.data[li].op == IR_LOAD_PTR
                        && fn->insts.data[li].a >= 0
                        && fn->insts.data[li].a < nvals_f
                        && ssa_def[fn->insts.data[li].a] >= 0
                        && raw_uses[fn->insts.data[li].a] <= auses)
                        fused_skip[ssa_def[fn->insts.data[li].a]] = 1;
                }
                mark_reg(needed, ssa_uses_f, nvals_f, other);
                /* Register RMW still needs a GP operand.  If the earlier
                 * sole-use CONST skip dropped a TRUNC-hidden immediate,
                 * put that chain back so or %reg, mem is defined. */
                unskip_const_imm_chain(fn, ssa_def, fused_skip, needed,
                                       nvals_f, other);
                if (st_idx >= 0)
                    mark_reg(needed, ssa_uses_f, nvals_f, st_idx);
                /* Indexed abs32 only: remat rebuilds mask/index at andb.
                 * Also drop the load-side index tree (distinct SAR SSA). */
                if (st_gname && st_idx >= 0) {
                    /* Do not skip the mask/index trees unless remat is
                     * guaranteed (SSA-promoted i has no frame load). */
                    int remat_ok =
                        can_remat_rmw_operand(fn, ssa_def, ra, alloca_off,
                                              other)
                        && can_remat_rmw_operand(fn, ssa_def, ra, alloca_off,
                                                 st_idx);
                    IRValue lix_skip = -1;
                    if (fn->insts.data[li].op == IR_LOAD_PTR
                        && fn->insts.data[li].a >= 0) {
                        IRValue lb = -1, lix = -1;
                        int lsc = 0, ldisp = 0;
                        if (local_abs_af(ir, fn, ssa_def, alloca_off,
                                         fn->insts.data[li].a,
                                         &lb, &lix, &lsc, &ldisp)
                            && lix >= 0) {
                            if (!can_remat_rmw_operand(fn, ssa_def, ra,
                                                       alloca_off, lix))
                                remat_ok = 0;
                            else
                                lix_skip = lix;
                        }
                    }
                    if (remat_ok) {
                        fused_skip_remat_tree(fused_skip, fn, ssa_def, raw_uses,
                                              nvals_f, alloca_off, other, 0);
                        fused_skip_remat_tree(fused_skip, fn, ssa_def, raw_uses,
                                              nvals_f, alloca_off, st_idx, 0);
                        if (lix_skip >= 0)
                            fused_skip_remat_tree(fused_skip, fn, ssa_def,
                                                  raw_uses, nvals_f,
                                                  alloca_off, lix_skip, 0);
                    }
                }
            }
            (void)rop;
        }
        /* EQ/NE vs 0 after a sole-use ZF-setting ALU (BAND/BOR/BXOR/ADD/SUB/NEG):
         * emit xor; alu; setcc so the alu's flags feed setcc (sieve is_prime).
         * ALU is re-emitted at the compare, so CONST of the zero (and other
         * non-ALU materializations) between them are fine. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cmp = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (cmp->op != IR_EQ && cmp->op != IR_NE) continue;
            int64_t zimm = 0;
            if (!ssa_const_imm(fn, ssa_def, cmp->b, &zimm) || zimm != 0)
                continue;
            if (cmp->a < 0 || cmp->a >= nvals_f || raw_uses[cmp->a] != 1)
                continue;
            if (!value_unique_def(fn, cmp->a) || ssa_def[cmp->a] < 0)
                continue;
            int ai = ssa_def[cmp->a];
            if (skip_body[ai] || fused_skip[ai]) continue;
            const IRInst *alu = &fn->insts.data[ai];
            if (alu->op != IR_BAND && alu->op != IR_BOR && alu->op != IR_BXOR
                && alu->op != IR_ADD && alu->op != IR_SUB && alu->op != IR_NEG)
                continue;
            int blocked = 0;
            for (int k = ai + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                const IRInst *m = &fn->insts.data[k];
                if (m->op == IR_DBG_VALUE || m->op == IR_CONST) continue;
                blocked = 1;
                break;
            }
            if (blocked) continue;
            alu_setcc_at[uj] = ai;
            fused_skip[ai] = 1;
            mark_reg(needed, ssa_uses_f, nvals_f, alu->a);
            if (alu->op != IR_NEG)
                mark_reg(needed, ssa_uses_f, nvals_f, alu->b);
            if (cmp->b >= 0 && cmp->b < nvals_f && raw_uses[cmp->b] == 1)
                needed[cmp->b] = 0;
        }
        /* ADD/SUB → EQ/NE 0 → CBR: keep ZF from the alu and jcc (gcc
         * empty-loop countdown: sub $1; jne).  Overrides a plain fused_cmp
         * on the same CBR so we do not re-emit test/cmp. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj] || fused_skip[uj]) continue;
            if (cb->a < 0 || cb->a >= nvals_f || raw_uses[cb->a] != 1) continue;
            if (ssa_def[cb->a] < 0) continue;
            int ci = ssa_def[cb->a];
            if (skip_body[ci]) continue;
            /* fused_cmp may already have claimed this EQ/NE — take it over. */
            if (fused_skip[ci] && fused_cmp_at[uj] != ci) continue;
            const IRInst *cmp = &fn->insts.data[ci];
            if (cmp->op != IR_EQ && cmp->op != IR_NE) continue;
            int64_t zimm = 0;
            if (!ssa_const_imm(fn, ssa_def, cmp->b, &zimm) || zimm != 0)
                continue;
            if (cmp->a < 0 || cmp->a >= nvals_f || ssa_def[cmp->a] < 0)
                continue;
            int ai = ssa_def[cmp->a];
            /* Peel identity COPY iv=iv sitting after the latch SUB. */
            for (int peel = 0; peel < 4 && ai >= 0; peel++) {
                if (skip_body[ai] || fused_skip[ai]) break;
                const IRInst *pe = &fn->insts.data[ai];
                if (pe->op == IR_COPY && pe->dst == cmp->a && pe->a == cmp->a
                    && pe->a >= 0 && ssa_def[pe->a] >= 0
                    && ssa_def[pe->a] < ai) {
                    ai = ssa_def[pe->a];
                    continue;
                }
                break;
            }
            if (ai < 0 || skip_body[ai] || fused_skip[ai]) continue;
            const IRInst *alu = &fn->insts.data[ai];
            /* Multi-def IVs (countdown `iv = iv - 1`) are fine: ssa_def is
             * the latch SUB/ADD.  Require that ALU defines the compared value. */
            if (alu->dst != cmp->a) continue;
            if (alu->op != IR_ADD && alu->op != IR_SUB) continue;
            if (alu->is_float) continue;
            int blocked = 0;
            for (int k = ai + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                const IRInst *m = &fn->insts.data[k];
                if (m->op == IR_DBG_VALUE || m->op == IR_CONST || m->op == IR_COPY)
                    continue;
                if (k == ci) continue;
                blocked = 1;
                break;
            }
            if (blocked) continue;
            alu_cbr_at[uj] = ai;
            fused_skip[ai] = 1;
            fused_skip[ci] = 1;
            fused_cmp_at[uj] = -1;
            mark_reg(needed, ssa_uses_f, nvals_f, alu->a);
            mark_reg(needed, ssa_uses_f, nvals_f, alu->b);
            if (cmp->b >= 0 && cmp->b < nvals_f && raw_uses[cmp->b] == 1)
                needed[cmp->b] = 0;
            fused_inv_at[uj] = (char)(cmp->op == IR_EQ);
        }
        /* Sole-use ADD+imm consumed only as a call arg (stack or GP reg):
         * skip the early lea(+spill) and rematerialize at the call.  Covers
         * frame-based sret (reload i) and PARAM-based combine_stack
         * (lea from the param home after stack pushes, before reg moves). */
        if (g_codegen_o1_mode) {
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                const IRInst *c = &fn->insts.data[uj];
                if (c->op != IR_CALL || skip_body[uj] || fused_skip[uj])
                    continue;
                int nargs = c->call_nargs;
                if (nargs <= 0) continue;
                if (nargs > IR_CALL_MAX_ARGS) nargs = IR_CALL_MAX_ARGS;
                for (int k = 0; k < nargs; k++) {
                    IRValue av = c->call_args[k];
                    if (av < 0 || av >= nvals_f || raw_uses[av] != 1) continue;
                    if (value_is_float_class(fn, av) || value_is_ld(fn, av))
                        continue;
                    if (!value_unique_def(fn, av) || ssa_def[av] < 0) continue;
                    /* Only skip spilled temps.  Register-homed ADD(param,imm)
                     * stay emitted — rematting them at every call site while
                     * skipping the def miscompiled stage2 (param home still
                     * live in RA but never written).  Call-site remat still
                     * fires when the home was spilled or overwritten. */
                    if (gp_home(ra, av) >= 0) continue;
                    int di = ssa_def[av];
                    if (skip_body[di] || fused_skip[di]) continue;
                    const IRInst *d = &fn->insts.data[di];
                    if (d->op != IR_ADD || d->is_float) continue;
                    int64_t imm = 0;
                    IRValue base = -1;
                    if (ssa_const_imm(fn, ssa_def, d->b, &imm) && imm_fits_i32(imm))
                        base = d->a;
                    else if (ssa_const_imm(fn, ssa_def, d->a, &imm)
                             && imm_fits_i32(imm))
                        base = d->b;
                    else
                        continue;
                    if (base < 0 || base >= nvals_f || ssa_def[base] < 0
                        || !value_unique_def(fn, base))
                        continue;
                    int base_frame = 0, base_ldi = -1, base_param = 0;
                    const IRInst *bd = &fn->insts.data[ssa_def[base]];
                    IRValue bcur = base;
                    for (int peel = 0; peel < 4 && bd->op == IR_COPY
                         && bd->a >= 0 && bd->a < nvals_f
                         && ssa_def[bd->a] >= 0
                         && value_unique_def(fn, bd->a); peel++) {
                        bcur = bd->a;
                        bd = &fn->insts.data[ssa_def[bcur]];
                    }
                    if ((bd->op == IR_LOAD || bd->op == IR_LOAD_PTR)) {
                        int off = 0;
                        if (fold_ptr_off(fn, ssa_def, alloca_off, bd->a,
                                         &off, 0) && off != 0) {
                            base_frame = 1;
                            base_ldi = ssa_def[base];
                        }
                    } else if (bd->op == IR_PARAM && !bd->force_stack
                               && gp_home(ra, bcur) >= 0) {
                        base_param = 1;
                    }
                    if (!base_frame && !base_param) continue;
                    /* Only-call-arg: no other non-call use of av. */
                    int only_call = 1;
                    for (size_t ui = 0; ui < fn->insts.len && only_call; ui++) {
                        const IRInst *u = &fn->insts.data[ui];
                        if (u->op == IR_LABEL || u->op == IR_BR
                            || u->op == IR_DBG_VALUE)
                            continue;
                        if ((u->op == IR_CALL || u->op == IR_ASM)
                            && u->call_args) {
                            int hit = 0;
                            for (int ak = 0; ak < u->call_nargs; ak++)
                                if (u->call_args[ak] == av) { hit = 1; break; }
                            if (hit) continue;
                        }
                        if (u->op != IR_ADDR && u->a == av) only_call = 0;
                        else if (u->op != IR_CBR && u->op != IR_CALL
                                 && u->op != IR_ASM && u->b == av)
                            only_call = 0;
                        else if ((u->op == IR_RETURN || u->op == IR_SELECT)
                                 && u->c == av)
                            only_call = 0;
                    }
                    if (!only_call) continue;
                    fused_skip[di] = 1;
                    if (base_frame && raw_uses[base] == 1) {
                        needed[base] = 0;
                        if (base_ldi >= 0) fused_skip[base_ldi] = 1;
                    } else {
                        mark_reg(needed, ssa_uses_f, nvals_f, base);
                    }
                    if (base == d->a && d->b >= 0 && d->b < nvals_f
                        && raw_uses[d->b] == 1)
                        needed[d->b] = 0;
                    if (base == d->b && d->a >= 0 && d->a < nvals_f
                        && raw_uses[d->a] == 1)
                        needed[d->a] = 0;
                }
            }
        } else {
            /* O0: keep prior stack-only frame remat skip. */
            int is_win_sa = (target_current()->os == TOS_WINDOWS);
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                const IRInst *c = &fn->insts.data[uj];
                if (c->op != IR_CALL || skip_body[uj] || fused_skip[uj])
                    continue;
                int nargs = c->call_nargs;
                if (nargs <= 0) continue;
                if (nargs > IR_CALL_MAX_ARGS) nargs = IR_CALL_MAX_ARGS;
                int n_gp = 0, n_xmm = 0;
                for (int k = 0; k < nargs; k++) {
                    IRValue av = c->call_args[k];
                    int on_stack = 0;
                    if (is_win_sa) {
                        on_stack = (k >= 4);
                    } else {
                        int is_ld = value_is_ld(fn, av);
                        int is_float = !is_ld && value_is_float_class(fn, av);
                        unsigned char flags =
                            (c->call_arg_on_stack && c->call_arg_on_stack[k])
                            ? c->call_arg_on_stack[k] : 0;
                        int force_stack = (flags & CALL_ARG_STACK) || is_ld;
                        if (force_stack) {
                            on_stack = !(flags & (CALL_ARG_BLOB | CALL_ARG_AGG));
                        } else if (is_float) {
                            if (n_xmm < 8) n_xmm++;
                            else on_stack = 1;
                        } else {
                            if (n_gp < 6) n_gp++;
                            else on_stack = 1;
                        }
                    }
                    if (!on_stack) continue;
                    if (av < 0 || av >= nvals_f || raw_uses[av] != 1) continue;
                    if (value_is_float_class(fn, av) || value_is_ld(fn, av))
                        continue;
                    if (!value_unique_def(fn, av) || ssa_def[av] < 0) continue;
                    if (gp_home(ra, av) >= 0) continue;
                    int di = ssa_def[av];
                    if (skip_body[di] || fused_skip[di]) continue;
                    const IRInst *d = &fn->insts.data[di];
                    if (d->op != IR_ADD || d->is_float) continue;
                    int64_t imm = 0;
                    IRValue base = -1;
                    if (ssa_const_imm(fn, ssa_def, d->b, &imm) && imm_fits_i32(imm))
                        base = d->a;
                    else if (ssa_const_imm(fn, ssa_def, d->a, &imm)
                             && imm_fits_i32(imm))
                        base = d->b;
                    else
                        continue;
                    int base_frame = 0;
                    int base_ldi = -1;
                    if (base >= 0 && base < nvals_f
                        && ssa_def[base] >= 0 && value_unique_def(fn, base)) {
                        const IRInst *ld = &fn->insts.data[ssa_def[base]];
                        int off = 0;
                        if ((ld->op == IR_LOAD || ld->op == IR_LOAD_PTR)
                            && fold_ptr_off(fn, ssa_def, alloca_off, ld->a,
                                           &off, 0) && off != 0) {
                            base_frame = 1;
                            base_ldi = ssa_def[base];
                        }
                    }
                    if (!base_frame) continue;
                    fused_skip[di] = 1;
                    if (raw_uses[base] == 1) {
                        needed[base] = 0;
                        if (base_ldi >= 0) fused_skip[base_ldi] = 1;
                    } else {
                        mark_reg(needed, ssa_uses_f, nvals_f, base);
                    }
                    if (base == d->a && d->b >= 0 && d->b < nvals_f
                        && raw_uses[d->b] == 1)
                        needed[d->b] = 0;
                    if (base == d->b && d->a >= 0 && d->a < nvals_f
                        && raw_uses[d->a] == 1)
                        needed[d->a] = 0;
                }
            }
        }


        /* Sole-use frame LOAD → ADDO/SUBO/MULO operand: remat into ALU acc
         * (overflow hot path loads a/b without home bounce). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *ov = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (!ir_op_with_overflow(ov->op)) continue;
            IRValue srcs[2] = { ov->a, ov->b };
            for (int si = 0; si < 2; si++) {
                IRValue sv = srcs[si];
                if (sv < 0 || sv >= nvals_f || raw_uses[sv] != 1) continue;
                if (!value_unique_def(fn, sv) || ssa_def[sv] < 0) continue;
                int64_t imm = 0;
                if (ssa_const_imm(fn, ssa_def, sv, &imm)) continue;
                int li = ssa_def[sv];
                if (skip_body[li] || fused_skip[li]) continue;
                const IRInst *ld = &fn->insts.data[li];
                int off = 0;
                if ((ld->op != IR_LOAD && ld->op != IR_LOAD_PTR)
                    || !fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &off, 0)
                    || off == 0)
                    continue;
                fused_skip[li] = 1;
                if (ld->op == IR_LOAD_PTR && ld->a >= 0 && ld->a < nvals_f
                    && raw_uses[ld->a] == 1 && ssa_def[ld->a] >= 0)
                    fused_skip[ssa_def[ld->a]] = 1;
            }
        }
        /* Sole-use frame LOAD → shift/ROL/bitwise with imm: rematerialize
         * into the acc and skip the LOAD (is_prime i>>3 / i&7; union rotate). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *al = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (al->op != IR_SHR && al->op != IR_SHL && al->op != IR_ROL
                && al->op != IR_BAND && al->op != IR_BOR && al->op != IR_BXOR)
                continue;
            if (al->is_float) continue;
            int64_t ia = 0, ib = 0;
            int fa = ssa_const_imm_chain(fn, ssa_def, al->a, &ia);
            int fb = ssa_const_imm_chain(fn, ssa_def, al->b, &ib);
            if (fa == fb) continue;
            /* Shift/ROL count in b must be the imm for remat-of-a path; if the
             * load is the count (1<<load), isel uses %cl not remat. */
            if ((al->op == IR_SHR || al->op == IR_SHL || al->op == IR_ROL) && !fb)
                continue;
            /* Only skip the load when isel will rematerialize it.  An imm64
             * (`const ^ k`, k a loop induction) does not fit the ALU imm
             * encoding, so the register form reads the operand's home.  The
             * compare that materializes the loop bound reuses that home;
             * a skipped load then xors the bound (0x40 / 0x1000) instead of k. */
            {
                int64_t immv = fb ? ib : ia;
                int imm_ok = (al->op == IR_SHR || al->op == IR_SHL
                              || al->op == IR_ROL)
                    ? (immv >= 0 && immv < 64)
                    : (imm_fits_i32(immv) || imm_fits_bitwise_u32(immv));
                if (!imm_ok) continue;
            }
            IRValue sv = fb ? al->a : al->b;
            /* Peel sole-use TRUNC/COPY to the frame load (`op & 15`). */
            int chain[8], nchain = 0, li = -1;
            IRValue cur = sv;
            for (int depth = 0; depth < 8 && cur >= 0 && cur < nvals_f; depth++) {
                if (raw_uses[cur] != 1 || !value_unique_def(fn, cur)
                    || ssa_def[cur] < 0)
                    break;
                int di = ssa_def[cur];
                if (skip_body[di] || fused_skip[di]) break;
                const IRInst *d = &fn->insts.data[di];
                chain[nchain++] = di;
                if (d->op == IR_COPY || d->op == IR_TRUNC) {
                    cur = d->a;
                    continue;
                }
                if (d->op == IR_LOAD || d->op == IR_LOAD_PTR) {
                    li = di;
                }
                break;
            }
            if (li < 0) continue;
            const IRInst *ld = &fn->insts.data[li];
            if (ld->is_volatile) continue;
            int off = 0;
            if ((ld->op != IR_LOAD && ld->op != IR_LOAD_PTR)
                || !fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &off, 0)
                || off == 0)
                continue;
            for (int k = 0; k < nchain; k++)
                fused_skip[chain[k]] = 1;
            if (ld->op == IR_LOAD_PTR && ld->a >= 0 && ld->a < nvals_f
                && raw_uses[ld->a] == 1 && ssa_def[ld->a] >= 0)
                fused_skip[ssa_def[ld->a]] = 1;
        }
        /* Sole-use frame LOAD as a bitwise ALU operand (non-imm other side):
         * isel_arith remats via remat_sole_frame_load — skip the LOAD emit so
         * we do not get a dead reload before the rematerialized use. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *al = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (al->op != IR_BXOR && al->op != IR_BAND && al->op != IR_BOR)
                continue;
            if (al->is_float) continue;
            for (int side = 0; side < 2; side++) {
                IRValue sv = side ? al->b : al->a;
                IRValue ov = side ? al->a : al->b;
                if (sv < 0 || sv >= nvals_f || raw_uses[sv] != 1) continue;
                if (!value_unique_def(fn, sv) || ssa_def[sv] < 0) continue;
                int64_t imm = 0;
                /* Imm side already handled above. */
                if (ssa_const_imm_chain(fn, ssa_def, ov, &imm)) continue;
                if (ssa_const_imm_chain(fn, ssa_def, sv, &imm)) continue;
                int li = ssa_def[sv];
                if (skip_body[li] || fused_skip[li]) continue;
                const IRInst *ld = &fn->insts.data[li];
                if (ld->is_volatile) continue;
                int off = 0;
                if ((ld->op != IR_LOAD && ld->op != IR_LOAD_PTR)
                    || !fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &off, 0)
                    || off == 0)
                    continue;
                fused_skip[li] = 1;
                if (ld->op == IR_LOAD_PTR && ld->a >= 0 && ld->a < nvals_f
                    && raw_uses[ld->a] == 1 && ssa_def[ld->a] >= 0)
                    fused_skip[ssa_def[ld->a]] = 1;
            }
        }
        /* BAND/BOR/BXOR, and ADD/SUB of two param-home LOADs (width<=8). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *al = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if ((al->op != IR_BXOR && al->op != IR_BAND && al->op != IR_BOR
                 && al->op != IR_ADD && al->op != IR_SUB)
                || al->is_float)
                continue;
            if (al->width > 8) continue;
            int off_a = 0, off_b = 0, ok_a = 0, ok_b = 0;
            for (int side = 0; side < 2; side++) {
                IRValue sv = side ? al->b : al->a;
                int *out = side ? &off_b : &off_a;
                int *ok = side ? &ok_b : &ok_a;
                if (sv < 0 || sv >= nvals_f || raw_uses[sv] != 1) continue;
                if (!value_unique_def(fn, sv) || ssa_def[sv] < 0) continue;
                int64_t imm = 0;
                if (ssa_const_imm(fn, ssa_def, sv, &imm)) continue;
                int li = ssa_def[sv];
                if (skip_body[li] || fused_skip[li]) continue;
                const IRInst *ld = &fn->insts.data[li];
                if (ld->is_volatile) continue;
                int off = 0;
                if (ld->op == IR_LOAD && ld->a >= 0 && ld->a < nvals_f
                    && alloca_off[ld->a] != 0)
                    off = alloca_off[ld->a];
                else if (ld->op == IR_LOAD_PTR
                         && fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &off, 0))
                    ;
                else
                    continue;
                if (off == 0) continue;
                *out = off;
                *ok = 1;
            }
            if (!ok_a || !ok_b) continue;
            /* ADD/SUB mem-fold only when both slots are param homes — broader
             * fold broke ternary_basic / torture (select temps). */
            if (al->op == IR_ADD || al->op == IR_SUB) {
                /* i128 low-half is width 8 on param homes — keep w==4 only. */
                if (al->width != 4) continue;
                int pa = 0, pb = 0;
                if (!param_home_off) continue;
                for (int p = 0; p < nparams; p++) {
                    if (param_home_off[p] == off_a) pa = 1;
                    if (param_home_off[p] == off_b) pb = 1;
                }
                if (!pa || !pb) continue;
            }
            /* Keep a in reg, op from b's slot (gcc shape). Always skip RHS
             * LOAD (mem operand). Skip LHS LOAD only when remat can rebuild
             * it via fold_ptr_off (plain alloca IR_LOAD remat can fail). */
            alu_mem_off[uj] = off_b;
            alu_mem_side[uj] = 1;
            {
                int la = ssa_def[al->a], lb = ssa_def[al->b];
                if (lb >= 0 && lb < (int)ninst_f) fused_skip[lb] = 1;
                if (la >= 0 && la < (int)ninst_f) {
                    const IRInst *lda = &fn->insts.data[la];
                    int roff = 0;
                    if ((lda->op == IR_LOAD || lda->op == IR_LOAD_PTR)
                        && fold_ptr_off(fn, ssa_def, alloca_off, lda->a, &roff, 0)
                        && roff != 0)
                        fused_skip[la] = 1;
                }
            }
        }
        /* Call results consumed only by a CBR: leave in RAX and test there
         * (sieve `if (is_prime(i))`) instead of rax→home→test.
         * ADD/SUB sole-use marks are applied later, after fused_skip settles. */
        char *call_cbr_rax = xmalloc(nvals_f ? nvals_f : 1);
        memset(call_cbr_rax, 0, nvals_f ? nvals_f : 1);
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *cb = &fn->insts.data[uj];
            if (cb->op != IR_CBR || skip_body[uj] || fused_skip[uj]) continue;
            if (cb->a < 0 || cb->a >= nvals_f || raw_uses[cb->a] != 1) continue;
            if (ssa_def[cb->a] < 0 || !value_unique_def(fn, cb->a)) continue;
            int ci = ssa_def[cb->a];
            if (skip_body[ci] || fused_skip[ci]) continue;
            if (fn->insts.data[ci].op != IR_CALL) continue;
            if (value_is_float_class(fn, cb->a) || value_is_ld(fn, cb->a))
                continue;
            int blocked = 0;
            for (int k = ci + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                if (fn->insts.data[k].op == IR_DBG_VALUE) continue;
                blocked = 1;
                break;
            }
            if (!blocked) call_cbr_rax[cb->a] = 1;
        }
        /* When VADD/VBXOR emit will fold all three pointers to [rbp+off],
         * drop sole-use src pointer SSAs from needed[] so ADDR leas go away.
         * Require dst foldable too — otherwise ensure_reg would miss the lea.
         * A dest/src ADDR shared by several folded vec ops (c=a+b; a=c^b)
         * still has raw_uses>1; skip it once every use is folded. */
        char *vec_folded = xmalloc(ninst_f ? ninst_f : 1);
        memset(vec_folded, 0, ninst_f ? ninst_f : 1);
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *v = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (v->op != IR_VADD && v->op != IR_VSUB && v->op != IR_VMUL
                && v->op != IR_VDIV && v->op != IR_VBAND && v->op != IR_VBOR
                && v->op != IR_VBXOR)
                continue;
            if (v->width != 16) continue;
            int elem_sz = (int)v->imm;
            if (v->op == IR_VDIV
                || (v->op == IR_VMUL && !v->is_float
                    && (elem_sz == 1 || elem_sz >= 8)))
                continue;
            int oa = 0, ob = 0, od = 0;
            if (!fold_ptr_off(fn, ssa_def, alloca_off, v->a, &oa, 0) || oa == 0)
                continue;
            if (!fold_ptr_off(fn, ssa_def, alloca_off, v->b, &ob, 0) || ob == 0)
                continue;
            int fd = 0;
            for (size_t k = 0; k < uj; k++) {
                const IRInst *ad = &fn->insts.data[k];
                if (ad->op == IR_ADDR && ad->dst == v->dst
                    && ad->a >= 0 && ad->a < fn->next_value_id
                    && alloca_off[ad->a] != 0
                    && !alloca_dyn_align(fn, ssa_def, ad->a)) {
                    od = alloca_off[ad->a];
                    fd = 1;
                    break;
                }
            }
            if (!fd || od == 0) continue;
            vec_folded[uj] = 1;
            if (v->a >= 0 && v->a < nvals_f && raw_uses[v->a] == 1)
                needed[v->a] = 0;
            if (v->b >= 0 && v->b < nvals_f && raw_uses[v->b] == 1)
                needed[v->b] = 0;
        }
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *ad = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (ad->op != IR_ADDR || ad->dst < 0 || ad->dst >= nvals_f)
                continue;
            if (ad->a < 0 || ad->a >= nvals_f || alloca_off[ad->a] == 0)
                continue;
            int ok = 1, saw = 0;
            for (size_t k = 0; k < fn->insts.len && ok; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                const IRInst *u = &fn->insts.data[k];
                if (u->op == IR_DBG_VALUE) continue;
                if (u->op == IR_ADDR && u->dst == ad->dst) continue;
                if (u->call_args && u->call_nargs > 0) {
                    for (int ai = 0; ai < u->call_nargs; ai++) {
                        if (u->call_args[ai] == ad->dst) { ok = 0; break; }
                    }
                    if (!ok) break;
                }
                if (u->a != ad->dst && u->b != ad->dst && u->c != ad->dst
                    && u->dst != ad->dst)
                    continue;
                if (!vec_folded[k]) { ok = 0; break; }
                saw = 1;
            }
            if (ok && saw) {
                fused_skip[uj] = 1;
                needed[ad->dst] = 0;
            }
        }
        free(vec_folded);
        /* Call result sole-use STORE to frame: movl %eax, off (fptr). */
        int *call_store_off = xmalloc((size_t)nvals_f * sizeof(int));
        int *call_store_w = xmalloc((size_t)nvals_f * sizeof(int));
        memset(call_store_off, 0, (size_t)nvals_f * sizeof(int));
        memset(call_store_w, 0, (size_t)nvals_f * sizeof(int));
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *st = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (st->op != IR_STORE && st->op != IR_STORE_PTR) continue;
            if (st->width != 4 && st->width != 8) continue;
            if (st->b < 0 || st->b >= nvals_f || raw_uses[st->b] != 1) continue;
            if (!value_unique_def(fn, st->b) || ssa_def[st->b] < 0) continue;
            int ci = ssa_def[st->b];
            if (skip_body[ci] || fused_skip[ci]) continue;
            if (fn->insts.data[ci].op != IR_CALL) continue;
            if (value_is_float_class(fn, st->b) || value_is_ld(fn, st->b))
                continue;
            /* Indirect calls only (fptr).  Named-call STORE_PTR fold can
             * disagree with the ternary join home (gcc_torture_20121108_1). */
            if (fn->insts.data[ci].call_name != NULL)
                continue;
            /* ADDR/CONST/DBG between CALL and STORE are fine: they do not
             * clobber RAX and the store target lea is usually here. */
            int blocked = 0;
            for (int k = ci + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                int kop = (int)fn->insts.data[k].op;
                if (kop == IR_DBG_VALUE || kop == IR_ADDR || kop == IR_CONST)
                    continue;
                /* Anything that consumes the call result forces a home. */
                const IRInst *ki = &fn->insts.data[k];
                if (ki->a == st->b || ki->b == st->b || ki->c == st->b) {
                    blocked = 1; break;
                }
                if (kop == IR_CALL || kop == IR_STORE || kop == IR_STORE_PTR
                    || kop == IR_LOAD || kop == IR_LOAD_PTR
                    || kop == IR_BR || kop == IR_CBR || kop == IR_BR_TABLE
                    || kop == IR_LABEL || kop == IR_RETURN) {
                    blocked = 1; break;
                }
                /* Conservative: other ALU between call and store is rare and
                 * may clobber RAX via codegen — block. */
                blocked = 1;
                break;
            }
            if (blocked) continue;
            int off = 0;
            int ok = 0;
            if (st->op == IR_STORE && st->a >= 0 && st->a < nvals_f
                && alloca_off[st->a] != 0) {
                off = alloca_off[st->a];
                ok = 1;
            } else if (st->op == IR_STORE_PTR
                       && fold_ptr_off(fn, ssa_def, alloca_off, st->a, &off, 0))
                ok = 1;
            if (!ok || off == 0) continue;
            call_store_off[st->b] = off;
            call_store_w[st->b] = st->width > 0 ? st->width : 4;
            fused_skip[uj] = 1;
            call_cbr_rax[st->b] = 1;
        }
        /* GP values whose sole use is a scalar IR_RETURN: leave the def in
         * RAX and skip the home shuttle.  Jump-table functions get this for
         * any return value (switch case arms).  Elsewhere: compares (sieve
         * is_prime) and scalar ALU binops (fptr op_* leaves). */
        char *ret_only = xmalloc(nvals_f ? nvals_f : 1);
        memset(ret_only, 0, nvals_f ? nvals_f : 1);
        int has_br_table = 0;
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            if (fn->insts.data[uj].op == IR_BR_TABLE) { has_br_table = 1; break; }
        }
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *r = &fn->insts.data[uj];
            if (r->op != IR_RETURN || skip_body[uj] || fused_skip[uj])
                continue;
            if (r->a < 0 || r->a >= nvals_f) continue;
            /* Aggregate return: only a constant low eightbyte whose sole
             * use is this RETURN is rematerialized into RAX.  A non-constant
             * low half, or a high half, keeps the existing home copy. */
            if (r->b != -1) {
                if (!g_codegen_o1_mode) continue;
                if (ssa_def[r->a] < 0) continue;
                if (fn->insts.data[ssa_def[r->a]].op != IR_CONST
                    || fn->insts.data[ssa_def[r->a]].is_float)
                    continue;
            }
            if (value_is_float_class(fn, r->a) || value_is_ld(fn, r->a))
                continue;
            if (ssa_def[r->a] < 0) continue;
            int def_i = ssa_def[r->a];
            if (def_i >= (int)uj) continue;
            /* Uses after the last def — 2-addr IR counts the def's own
             * operand as a raw_use of dst, so require sole post-def use
             * (the RETURN) rather than raw_uses==1. */
            int post = 0;
            for (size_t k = (size_t)def_i + 1; k < fn->insts.len; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                const IRInst *u = &fn->insts.data[k];
                if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                    continue;
                if (u->op != IR_ADDR && u->a == r->a) post++;
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == r->a)
                    post++;
                if (u->op == IR_SELECT && u->c == r->a) post++;
                if (u->op == IR_CALL) {
                    if (u->call_callee == r->a) post++;
                    for (int ak = 0; ak < u->call_nargs; ak++)
                        if (u->call_args[ak] == r->a) post++;
                }
            }
            if (post != 1) continue;
            int dop = fn->insts.data[def_i].op;
            /* IR_CONST rematerializes at RETURN (mov imm,eax) — no need for
             * adjacency across printf (strength/fre return 0). */
            if (dop == IR_CONST && !fn->insts.data[def_i].is_float) {
                ret_only[r->a] = 1;
                needed[r->a] = 0;
                continue;
            }
            int adj = 1;
            for (int k = def_i + 1; k < (int)uj; k++) {
                if (skip_body[k] || fused_skip[k]) continue;
                if (fn->insts.data[k].op == IR_DBG_VALUE) continue;
                if (fn->insts.data[k].op == IR_COPY
                    && fn->insts.data[k].dst == r->a)
                    continue;
                adj = 0;
                break;
            }
            {
                int di = def_i, peel = 0;
                while (peel++ < 4 && di >= 0
                       && fn->insts.data[di].op == IR_COPY
                       && fn->insts.data[di].a >= 0
                       && fn->insts.data[di].a < nvals_f
                       && ssa_def[fn->insts.data[di].a] >= 0)
                    di = ssa_def[fn->insts.data[di].a];
                if (di >= 0) {
                    def_i = di;
                    dop = fn->insts.data[def_i].op;
                }
            }
            if (!adj) {
                int leaf = 1;
                for (size_t ci = 0; ci < fn->insts.len && leaf; ci++) {
                    IROpcode co = fn->insts.data[ci].op;
                    if (co == IR_CALL || co == IR_ASM) leaf = 0;
                }
                if (!leaf) continue;
                if (dop != IR_BXOR && dop != IR_BAND && dop != IR_BOR
                    && dop != IR_ADD && dop != IR_SUB)
                    continue;
            }
            int alu_ok = (dop == IR_EQ || dop == IR_NE || dop == IR_LT
                          || dop == IR_LE || dop == IR_GT || dop == IR_GE
                          || dop == IR_BAND || dop == IR_BOR || dop == IR_BXOR
                          || dop == IR_ADD || dop == IR_SUB || dop == IR_MUL
                          || dop == IR_SHL || dop == IR_SHR || dop == IR_NEG
                          || dop == IR_BNOT || dop == IR_CALL);
            if (!has_br_table && !alu_ok) continue;
            /* Mark the return value and walk the leaf ALU accumulator chain
             * so leave_in_rax keeps the running xor/add in RAX (gcc work). */
            ret_only[r->a] = 1;
            if (!has_br_table) {
                IRValue chain[16];
                int nc = 0;
                chain[nc++] = r->a;
                for (int ci = 0; ci < nc; ci++) {
                    IRValue cv = chain[ci];
                    int cd = ssa_def[cv];
                    if (cd < 0) continue;
                    const IRInst *di = &fn->insts.data[cd];
                    IROpcode co = di->op;
                    if (co != IR_BXOR && co != IR_BAND && co != IR_BOR
                        && co != IR_ADD && co != IR_SUB && co != IR_MUL
                        && co != IR_SHL && co != IR_SHR && co != IR_NEG
                        && co != IR_BNOT)
                        continue;
                    IRValue ops[2] = { di->a, di->b };
                    int nop = (co == IR_NEG || co == IR_BNOT) ? 1 : 2;
                    for (int oi = 0; oi < nop; oi++) {
                        IRValue ov = ops[oi];
                        if (ov < 0 || ov >= nvals_f || ov == cv) continue;
                        if (ssa_def[ov] < 0) continue;
                        /* Consts are free; skip. */
                        if (fn->insts.data[ssa_def[ov]].op == IR_CONST)
                            continue;
                        /* Sole post-def use must be this chain def. */
                        int opost = 0, only = 1;
                        for (size_t k = (size_t)ssa_def[ov] + 1;
                             k < fn->insts.len; k++) {
                            if (skip_body[k] || fused_skip[k]) continue;
                            const IRInst *u = &fn->insts.data[k];
                            if (u->op == IR_LABEL || u->op == IR_BR
                                || u->op == IR_DBG_VALUE)
                                continue;
                            int hit = 0;
                            if (u->op != IR_ADDR && u->a == ov) hit = 1;
                            if (u->op != IR_CBR && u->op != IR_CALL
                                && u->op != IR_ASM && u->b == ov)
                                hit = 1;
                            if (u->op == IR_SELECT && u->c == ov) hit = 1;
                            if (!hit) continue;
                            opost++;
                            if ((int)k != cd) only = 0;
                        }
                        if (opost == 1 && only && nc < 16) {
                            ret_only[ov] = 1;
                            chain[nc++] = ov;
                        }
                    }
                }
            }
        }
        for (size_t uj = 0; uj + 3 < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            int is_sub = 0, zero_hi = 0;
            int hi = match_i128_carry(fn, raw_uses, uj, &is_sub, &zero_hi);
            if (hi < 0) continue;
            int span = hi - (int)uj;
            int blocked = 0;
            for (int k = 1; k <= span; k++) {
                if (skip_body[uj + (size_t)k] || fused_skip[uj + (size_t)k])
                    blocked = 1;
            }
            if (blocked) continue;
            carry_hi_at[uj] = hi;
            carry_is_sub[uj] = (char)is_sub;
            carry_zero_hi[uj] = (char)zero_hi;
            for (int k = 1; k <= span; k++)
                fused_skip[uj + (size_t)k] = 1;
        }
        /* mul64_wide emits MUL then UMULH of the same 64-bit inputs.
         * One `mul r/m64` writes both halves to RDX:RAX. */
        for (size_t uj = 0; uj + 1 < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            const IRInst *lo = &fn->insts.data[uj];
            const IRInst *hi = &fn->insts.data[uj + 1];
            if (lo->op != IR_MUL || hi->op != IR_UMULH) continue;
            if (lo->width != 8 || hi->width != 8 || lo->is_float || hi->is_float)
                continue;
            if (lo->dst < 0 || hi->dst < 0) continue;
            if (skip_body[uj + 1] || fused_skip[uj + 1]) continue;
            int same = (lo->a == hi->a && lo->b == hi->b)
                    || (lo->a == hi->b && lo->b == hi->a);
            if (!same) continue;
            mul_hi_at[uj] = (int)(uj + 1);
            fused_skip[uj + 1] = 1;
        }
        /* Adjacent DIV + MOD (or MOD + DIV) of the same inputs: one x86
         * div/idiv computes both quotient (RAX) and remainder (RDX). */
        for (size_t uj = 0; uj + 1 < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (skip_body[uj + 1] || fused_skip[uj + 1]) continue;
            const IRInst *d1 = &fn->insts.data[uj];
            const IRInst *d2 = &fn->insts.data[uj + 1];
            if (!((d1->op == IR_DIV && d2->op == IR_MOD)
                  || (d1->op == IR_MOD && d2->op == IR_DIV)))
                continue;
            if (d1->is_float || d2->is_float) continue;
            if (d1->dst < 0 || d2->dst < 0) continue;
            if (d1->a != d2->a || d1->b != d2->b) continue;
            if (d1->width != d2->width || d1->is_unsigned != d2->is_unsigned)
                continue;
            /* Signed power-of-2 DIV/MOD uses fast shift+bias instead of idiv. */
            {
                int64_t dv = 0;
                if (!d1->is_unsigned && (d1->width == 4 || d1->width == 8)
                    && ssa_const_imm(fn, ssa_def, d1->b, &dv)
                    && dv >= 2 && dv <= 0x40000000LL
                    && (((uint64_t)dv & ((uint64_t)dv - 1)) == 0))
                    continue;
            }
            divmod_at[uj] = (int)(uj + 1);
            fused_skip[uj + 1] = 1;
        }
        /* Adjacent LOAD_PTR(p) + ALU(v, other) + STORE_PTR(p, res) -> single
         * memory-destination RMW `add/sub/and/or/xor %reg, (%ptr)` (matmul C[i*N+j] += ...). */
        for (size_t uj = 0; uj + 2 < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (skip_body[uj + 1] || fused_skip[uj + 1]) continue;
            if (skip_body[uj + 2] || fused_skip[uj + 2]) continue;
            const IRInst *ld = &fn->insts.data[uj];
            const IRInst *al = &fn->insts.data[uj + 1];
            const IRInst *st = &fn->insts.data[uj + 2];
            if (ld->op != IR_LOAD_PTR || st->op != IR_STORE_PTR) continue;
            if (ld->is_volatile || st->is_volatile) continue;
            if (ld->a < 0 || ld->a != st->a) continue;
            if (ld->width != st->width || (ld->width != 4 && ld->width != 8)) continue;
            if (value_is_float_class(fn, ld->dst) || value_is_ld(fn, ld->dst)) continue;
            if (ld->dst < 0 || ld->dst >= nvals_f || raw_uses[ld->dst] != 1) continue;
            if (al->dst < 0 || al->dst >= nvals_f || raw_uses[al->dst] != 1) continue;
            if (al->is_float || al->width != ld->width || st->b != al->dst) continue;
            if (carry_hi_at[uj + 1] >= 0 || alu_mem_side[uj + 1] != 0) continue;
            if (mem_rmw[uj + 2] != 0) continue;
            uint8_t op = 0;
            if (al->op == IR_ADD) op = 0x01;
            else if (al->op == IR_SUB) op = 0x29;
            else if (al->op == IR_BAND) op = 0x21;
            else if (al->op == IR_BOR) op = 0x09;
            else if (al->op == IR_BXOR) op = 0x31;
            else continue;
            IRValue other = -1;
            if (al->a == ld->dst && al->b != ld->dst) other = al->b;
            else if (al->op != IR_SUB && al->b == ld->dst && al->a != ld->dst) other = al->a;
            else continue;
            if (other < 0) continue;
            /* Never fuse if `other` is a foldable constant — regalloc/needed[]
             * may have skipped materializing it for the ALU immediate path. */
            {
                int64_t dummy_c = 0;
                if (ssa_const_imm_chain(fn, ssa_def, other, &dummy_c)) continue;
            }
            /* Only fuse when folded/abs32/TLS/mem_rmw didn't already claim this store. */
            int dummy_off = 0;
            if (fold_ptr_off(fn, ssa_def, alloca_off, st->a, &dummy_off, 0)) continue;
            const char *gn = peel_gaddr_name_unique(fn, ssa_def, st->a);
            if (gn && gaddr_is_local_abs(ir, gn)) continue;
            {
                const char *tgn = peel_gaddr_tls_name_unique(fn, ssa_def, st->a);
                int tls_s = -1;
                if (tgn && tls_le_ok(out, tgn, &tls_s)) continue;
            }
            {
                IRValue tb = -1, ti = -1; int tsc = 0, tdisp = 0;
                if (local_abs_af(ir, fn, ssa_def, alloca_off, st->a, &tb, &ti, &tsc, &tdisp))
                    continue;
            }
            ptr_rmw_op[uj + 2] = op;
            ptr_rmw_val[uj + 2] = other;
            fused_skip[uj] = 1;
            fused_skip[uj + 1] = 1;
            /* If st->a is an AF_SIB ADD whose only two uses are the fused
             * LOAD_PTR and STORE_PTR, skip emitting the ADD too. */
            if (raw_uses[st->a] == 2 && ssa_def[st->a] >= 0) {
                IRValue ab = -1, ai = -1; int asc = 0, adisp = 0;
                int k = classify_ptr_addr(fn, ssa_def, alloca_off, st->a,
                                          &ab, &ai, &asc, &adisp);
                int ok_skip = (cg_real_delta(fn, ssa_def[st->a], uj) == 0
                               && (k == AF_SIB || k == AF_RBP_IDX))
                              || (k == AF_SIB
                                  && af_disp_only_ok(fn, ssa_def, st->a, ab, ai));
                if (ok_skip) {
                    fused_skip[ssa_def[st->a]] = 1;
                    if (ai >= 0 && ai < nvals_f && ssa_def[ai] >= 0
                        && raw_uses[ai] == 1) {
                        IRValue inner = ai; int psc = 0;
                        if (peel_sib_scale(fn, ssa_def, ai, &inner, &psc))
                            fused_skip[ssa_def[ai]] = 1;
                    }
                }
            }
        }
        /* Adjacent LOAD_PTR(p) + ALU(acc, v) -> single memory-source ALU
         * `add/sub/and/or/xor (%base,%idx,scale), %acc` (stencil, flex, narrow).
         * One sole-use same-width TRUNC/COPY may sit between them (agg_copy
         * `(unsigned)ins.sbx`).  Do not widen across a ZEXT to i64 — that
         * miscompiled ftell/runtime when fused. */
        for (size_t uj = 0; uj + 1 < fn->insts.len; uj++) {
            if (skip_body[uj] || fused_skip[uj]) continue;
            const IRInst *ld = &fn->insts.data[uj];
            if (ld->op != IR_LOAD_PTR || ld->is_volatile) continue;
            if (ld->width != 4 && ld->width != 8) continue;
            if (value_is_ld(fn, ld->dst)) continue;
            if (ld->dst < 0 || ld->dst >= nvals_f || raw_uses[ld->dst] != 1) continue;
            size_t aj = uj + 1;
            int mid = -1;
            IRValue alu_in = ld->dst;
            while (aj < fn->insts.len) {
                if (skip_body[aj] || fused_skip[aj]) { aj++; continue; }
                if (fn->insts.data[aj].op == IR_DBG_VALUE) { aj++; continue; }
                break;
            }
            if (aj >= fn->insts.len) continue;
            const IRInst *bridge = &fn->insts.data[aj];
            if ((bridge->op == IR_COPY
                 || (bridge->op == IR_TRUNC && bridge->width == ld->width))
                && bridge->a == ld->dst
                && bridge->dst >= 0 && bridge->dst < nvals_f
                && raw_uses[bridge->dst] == 1
                && !value_is_float_class(fn, bridge->dst)
                && !value_is_ld(fn, bridge->dst)) {
                mid = (int)aj;
                alu_in = bridge->dst;
                aj++;
                while (aj < fn->insts.len) {
                    if (skip_body[aj] || fused_skip[aj]) { aj++; continue; }
                    if (fn->insts.data[aj].op == IR_DBG_VALUE) { aj++; continue; }
                    break;
                }
                if (aj >= fn->insts.len) continue;
            }
            if (skip_body[aj] || fused_skip[aj]) continue;
            const IRInst *al = &fn->insts.data[aj];
            if (al->dst < 0 || al->dst >= nvals_f || !needed[al->dst]) continue;
            if (al->width != ld->width) continue;
            int is_fp_ld = value_is_float_class(fn, ld->dst);
            if (is_fp_ld) {
                if (mid >= 0) continue;
                if (!al->is_float || value_is_ld(fn, al->dst)) continue;
                if (al->op != IR_FADD && al->op != IR_FSUB
                    && al->op != IR_FMUL && al->op != IR_FDIV)
                    continue;
                int fp_comm = (al->op == IR_FADD || al->op == IR_FMUL);
                int side_ok = (al->b == alu_in && al->a != alu_in)
                              || (fp_comm && al->a == alu_in && al->b != alu_in);
                if (!side_ok) continue;
            } else {
                if (al->is_float) continue;
                if (carry_hi_at[aj] >= 0 || alu_mem_side[aj] != 0) continue;
                if (al->op != IR_ADD && al->op != IR_SUB && al->op != IR_BAND
                    && al->op != IR_BOR && al->op != IR_BXOR)
                    continue;
                int side_ok = (al->b == alu_in && al->a != alu_in)
                              || (al->op != IR_SUB && al->a == alu_in && al->b != alu_in);
                if (!side_ok) continue;
                IRValue other = (al->a == alu_in) ? al->b : al->a;
                int64_t dummy_c = 0;
                if (ssa_const_imm_chain(fn, ssa_def, other, &dummy_c)) continue;
                if (al->op == IR_ADD && al->width == 8
                    && gep_last[al->dst] >= (int)aj + 1)
                    continue;
            }
            const char *gn = peel_gaddr_name_unique(fn, ssa_def, ld->a);
            if (gn && gaddr_is_local_abs(ir, gn)) continue;
            const char *tgn = peel_gaddr_tls_name_unique(fn, ssa_def, ld->a);
            int tls_s = -1;
            if (tgn && tls_le_ok(out, tgn, &tls_s)) continue;
            if (!g_codegen_o1_mode) {
                IRValue tb = -1, ti = -1; int tsc = 0, tdisp = 0;
                if (local_abs_af(ir, fn, ssa_def, alloca_off, ld->a, &tb, &ti, &tsc, &tdisp))
                    continue;
            }
            alu_ld_at[aj] = (int)uj;
            fused_skip[uj] = 1;
            if (mid >= 0) fused_skip[mid] = 1;
        }

        /* Sole-use GADDR fed only into a GP call-arg slot: skip the early
         * lea and rematerialize at the call (matches gcc printf lea → %rdi). */
        if (g_codegen_o1_mode) {
            for (size_t gj = 0; gj < fn->insts.len; gj++) {
                if (skip_body[gj] || fused_skip[gj]) continue;
                const IRInst *ga = &fn->insts.data[gj];
                if (ga->op != IR_GADDR || !ga->call_name) continue;
                if (ga->dst < 0 || ga->dst >= nvals_f || raw_uses[ga->dst] != 1)
                    continue;
                int sole_call = 0;
                int other_use = 0;
                for (size_t uj = 0; uj < fn->insts.len && !other_use; uj++) {
                    if (uj == gj) continue;
                    if (skip_body[uj] || fused_skip[uj]) continue;
                    const IRInst *u = &fn->insts.data[uj];
                    if (u->op == IR_CALL && u->call_args) {
                        for (int k = 0; k < u->call_nargs; k++) {
                            if (u->call_args[k] != ga->dst) continue;
                            if (u->call_arg_on_stack
                                && u->call_arg_on_stack[k]) {
                                other_use = 1;
                                break;
                            }
                            if (!value_is_float_class(fn, ga->dst))
                                sole_call = 1;
                            else
                                other_use = 1;
                            break;
                        }
                        continue;
                    }
                    if (u->a == ga->dst || u->b == ga->dst
                        || u->dst == ga->dst) {
                        other_use = 1;
                        break;
                    }
                    if (u->call_callee == ga->dst) {
                        other_use = 1;
                        break;
                    }
                }
                if (sole_call && !other_use) fused_skip[gj] = 1;
            }
            /* Local GADDR whose only register-needing user is COPY into
             * another GP home: skip the lea into the GADDR home and
             * rematerialize into the COPY destination (elides lea+mov and
             * a dead callee-saved push/pop).  Other uses may remain when
             * they fold without the GADDR register (local-abs load/store,
             * lock RMW/CAS as symb(%rip), &global+imm → lea symb+off).
             * Emit at the COPY so the dest home is defined there — safe
             * without proving the dest color is free at the GADDR.  The
             * GADDR home is then never written; refined collect_callee_saved
             * drops its push/pop. */
            for (size_t gj = 0; gj < fn->insts.len; gj++) {
                if (skip_body[gj] || fused_skip[gj]) continue;
                const IRInst *ga = &fn->insts.data[gj];
                if (ga->op != IR_GADDR || !ga->call_name) continue;
                if (ga->dst < 0 || ga->dst >= nvals_f) continue;
                if (value_is_float_class(fn, ga->dst) || value_is_ld(fn, ga->dst))
                    continue;
                if (!gaddr_is_local_abs(ir, ga->call_name)) continue;
                int sole_copy = -1;
                int other_use = 0;
                for (size_t uj = 0; uj < fn->insts.len && !other_use; uj++) {
                    if (uj == gj) continue;
                    if (skip_body[uj] || fused_skip[uj]) continue;
                    const IRInst *u = &fn->insts.data[uj];
                    int hits = 0;
                    if (u->op != IR_ADDR && u->a == ga->dst) hits = 1;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == ga->dst)
                        hits = 1;
                    if ((u->op == IR_RETURN || u->op == IR_SELECT)
                        && u->c == ga->dst)
                        hits = 1;
                    if (u->op == IR_RETURN && u->d == ga->dst) hits = 1;
                    if (u->op == IR_CALL) {
                        if (u->call_callee == ga->dst) hits = 1;
                        if (u->call_args) {
                            for (int k = 0; k < u->call_nargs; k++)
                                if (u->call_args[k] == ga->dst) hits = 1;
                        }
                    }
                    if (!hits) continue;
                    /* COPY into another GP home — the remat target. */
                    if (u->op == IR_COPY && u->a == ga->dst
                        && u->dst >= 0 && u->dst < nvals_f
                        && !value_is_float_class(fn, u->dst)
                        && !value_is_ld(fn, u->dst)) {
                        int ch = gp_home(ra, u->dst);
                        int gh = gp_home(ra, ga->dst);
                        if (ch < 0 || ch >= 16) {
                            other_use = 1;
                            break;
                        }
                        if (gh >= 0 && gh < 16 && gh == ch) {
                            other_use = 1;
                            break;
                        }
                        if (sole_copy >= 0) {
                            other_use = 1;
                            break;
                        }
                        sole_copy = (int)uj;
                        continue;
                    }
                    /* Local-abs load/store of &global folds to symb(%rip) /
                     * abs32 — no register for the GADDR.  Match the emit
                     * rip_sym gate so a float/ld or odd width cannot claim
                     * fold while still ensure_ptr'ing the home. */
                    if ((u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR)
                        && u->a == ga->dst) {
                        IRValue data = (u->op == IR_LOAD_PTR) ? u->dst : u->b;
                        if ((u->width == 1 || u->width == 2 || u->width == 4
                             || u->width == 8)
                            && data >= 0
                            && !value_is_float_class(fn, data)
                            && !value_is_ld(fn, data))
                            continue;
                        other_use = 1;
                        break;
                    }
                    /* lock RMW/CAS on a local GADDR folds to symb(%rip) —
                     * no register for the pointer. */
                    if (is_lock_rmw_atomic_call(u) && u->call_args
                        && u->call_args[0] == ga->dst)
                        continue;
                    /* ADD/SUB &global+imm remats as lea symb+off into its
                     * own home — does not read the GADDR register. */
                    if ((u->op == IR_ADD || u->op == IR_SUB) && !u->is_float) {
                        int64_t imm = 0;
                        if ((u->a == ga->dst
                             && ssa_const_imm(fn, ssa_def, u->b, &imm))
                            || (u->b == ga->dst
                                && ssa_const_imm(fn, ssa_def, u->a, &imm)))
                            continue;
                    }
                    other_use = 1;
                    break;
                }
                if (sole_copy >= 0 && !other_use) {
                    fused_skip[gj] = 1;
                    gaddr_lea_at_copy[sole_copy] = 1;
                }
            }
        }


        /* O1: lock xadd writes the old value into its register operand.  When
         * the delta is dead after __fakecc_ldadd and the dest's only user is
         * an ADD (acc += old), color the dest onto the delta's GP home so
         * xadd updates in place and the ADD three-reg lea/add sees old there.
         * If that former CS home then has no emitted def, refined
         * collect_callee_saved drops its push/pop. */
        if (g_codegen_o1_mode && ra && raw_uses) {
            RAResult *mra = (RAResult *)ra;
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                if (skip_body[uj] || fused_skip[uj]) continue;
                const IRInst *ci = &fn->insts.data[uj];
                if (ci->op != IR_CALL || !ci->call_name || ci->call_nargs < 2)
                    continue;
                if (strcmp(ci->call_name, "__fakecc_ldadd") != 0) continue;
                if (ci->dst < 0 || ci->dst >= nvals_f) continue;
                if (raw_uses[ci->dst] != 1) continue;
                IRValue val = ci->call_args[1];
                if (val < 0 || val >= nvals_f || raw_uses[val] != 1) continue;
                int vh = gp_home(ra, val);
                int dh = gp_home(ra, ci->dst);
                if (vh < 0 || vh == REG_RSP || vh >= 16) continue;
                if (dh == vh) continue;
                int ph = gp_home(ra, ci->call_args[0]);
                if (ph >= 0 && ph == vh) continue;
                /* Sole user must be ADD(acc, old) or ADD(old, acc). */
                int add_at = -1;
                IRValue add_dst = -1;
                for (size_t uk = 0; uk < fn->insts.len; uk++) {
                    if (uk == uj) continue;
                    if (skip_body[uk] || fused_skip[uk]) continue;
                    const IRInst *u = &fn->insts.data[uk];
                    int hits = 0;
                    if (u->a == ci->dst || u->b == ci->dst) hits = 1;
                    if (u->op == IR_SELECT && u->c == ci->dst) hits = 1;
                    if (u->op == IR_CALL && u->call_args) {
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == ci->dst) hits = 1;
                    }
                    if (!hits) continue;
                    if (u->op == IR_ADD && !u->is_float
                        && (u->a == ci->dst || u->b == ci->dst)
                        && add_at < 0) {
                        add_at = (int)uk;
                        add_dst = u->dst;
                        continue;
                    }
                    add_at = -2;
                    break;
                }
                if (add_at < 0 || add_dst < 0) continue;
                /* Do not place a long-lived ADD result into the delta home. */
                if (gp_home(ra, add_dst) == vh) continue;
                mra->reg[ci->dst] = vh;
            }
        }

        /* Drop spill slots for fused-away SSA so omit-fp callers do not keep
         * a dead sub $N for rematerialized call-arg ADD(param,imm). */
        if (g_codegen_o1_mode && ra && ra->spill_slot) {
            RAResult *mra = (RAResult *)ra; /* owned by fn during emit */
            int freed = 0;
            int old_spill_bytes = mra->stack_size;
            for (size_t fj = 0; fj < fn->insts.len; fj++) {
                if (!fused_skip[fj]) continue;
                const IRInst *fi = &fn->insts.data[fj];
                /* Only reclaim slots for rematerialized ADD+imm call args.
                 * Other fused_skip ops (loads, zext, …) may still reload. */
                if (fi->op != IR_ADD || fi->is_float) continue;
                if (fi->dst < 0 || fi->dst >= mra->num_values) continue;
                if (mra->spill_slot[fi->dst] < 0) continue;
                mra->spill_slot[fi->dst] = -1;
                freed = 1;
            }
            if (freed) {
                int nsp = 0;
                for (int v = 0; v < mra->num_values; v++) {
                    if (mra->reg[v] < 0 && mra->spill_slot[v] >= 0)
                        mra->spill_slot[v] = nsp++;
                }
                mra->num_spill_slots = nsp;
                {
                    int slots = nsp;
                    if (slots % 2 != 0) slots++;
                    mra->stack_size = 8 * slots;
                }
                int delta = old_spill_bytes - mra->stack_size;
                if (delta > 0 && prologue_stack >= delta) {
                    prologue_stack -= delta;
                    curr_prologue_stack = prologue_stack;
                }
            }
        }

        /* Variadic: compute the initial va_list field values.  The named args
         * consume the first gp_reg_idx GP and xmm_reg_idx FP register slots, so
         * the first variadic arg begins at those offsets in the save area.  The
         * overflow (stack) area starts after the named stack-passed args. */
        int va_gp_offset = 0, va_fp_offset = 0, va_overflow_off = 16;
        if (fn->is_variadic) {
            if (target_current()->os == TOS_WINDOWS) {
                va_overflow_off = 16 + 8 * win_arg_slot;
            } else {
                va_gp_offset = 8 * gp_reg_idx;
                va_fp_offset = 48 + 16 * xmm_reg_idx;
                va_overflow_off = 16 + 8 * stack_arg_idx;
            }
        }

        /* Drop callee-saved pushes for registers that only color fused-away
         * SSA.  With a frame pointer, keep the original CS hole so rbp
         * offsets stay valid (absorbed into `sub %rsp`).  omit-fp uses
         * rsp-relative addressing: shrink to the refined CS count instead
         * of leaving an unused hole (ifconv/ccp/forwprop were sub $0x18
         * with no spills of that pad). */
        {
            int layout_cs = cs_count;
            if (!naked && (skip_body || fused_skip)) {
                int refined[7];
                collect_callee_saved(ra, fn, refined, skip_body, fused_skip,
                                     param_home_off, nparams);
                int refined_n = refined[0] + refined[1] + refined[2]
                              + refined[3] + refined[4] + refined[5]
                              + refined[6];
                if (refined_n <= layout_cs) {
                    for (int ci = 0; ci < 7; ci++) cs_used[ci] = refined[ci];
                    if (omit_fp) {
                        curr_cs_count = refined_n;
                        curr_prologue_stack = prologue_stack;
                    } else {
                        prologue_stack += 8 * (layout_cs - refined_n);
                        curr_prologue_stack = prologue_stack;
                    }
                    if (target_current()->os == TOS_WINDOWS) {
                        win_npushed = 0;
                        memset(win_pushed, -1, sizeof win_pushed);
                        if (cs_used[0]) win_pushed[win_npushed++] = 3;
                        if (cs_used[1]) win_pushed[win_npushed++] = 12;
                        if (cs_used[2]) win_pushed[win_npushed++] = 13;
                        if (cs_used[3]) win_pushed[win_npushed++] = 6;
                        if (cs_used[4]) win_pushed[win_npushed++] = 7;
                        if (cs_used[5]) win_pushed[win_npushed++] = 14;
                        if (cs_used[6]) win_pushed[win_npushed++] = 15;
                    }
                }
            }
            if (!naked && sw.active) {
                /* gcc -O1: materialize the early const in %eax before test so
                 * the taken path is a bare ret (and skips CS push). */
                if (sw.ret_kind == 1) {
                    if (sw.ret_imm == 0 && sw.ret_width <= 4) {
                        emit_byte(&out->text, 0x31); /* xor %eax,%eax */
                        emit_byte(&out->text, 0xC0);
                        sw.ret_pre_eax = 1;
                    } else if (sw.ret_width <= 4
                               && sw.ret_imm == (int64_t)(int32_t)sw.ret_imm) {
                        emit_mov_imm32(&out->text, REG_RAX, (int32_t)sw.ret_imm);
                        sw.ret_pre_eax = 1;
                    }
                }
                sw_gate_ok = emit_shrink_wrap_gate(&out->text, fn, &sw, ra,
                                                   &sw_jcc_patch);
                if (!sw_gate_ok) {
                    sw.active = 0;
                } else {
                    /* Gate owns the entry compare.  Skip cmp/cbr and the
                     * early LABEL..RETURN so the slow path falls into the
                     * body label without a duplicate test.  Do not retarget
                     * label_off[early] (stub is private to the gate jcc). */
                    for (int si = sw.skip_lo; si <= sw.skip_hi; si++)
                        if (si >= 0 && (size_t)si < fn->insts.len)
                            skip_body[si] = 1;
                    for (size_t si = 0; si < fn->insts.len; si++) {
                        if (fn->insts.data[si].op == IR_LABEL
                            && (int)fn->insts.data[si].imm == sw.early_lbl) {
                            skip_body[si] = 1;
                            size_t j = si + 1;
                            while (j < fn->insts.len) {
                                IROpcode op = fn->insts.data[j].op;
                                if (op == IR_DBG_VALUE || op == IR_CONST) {
                                    skip_body[j] = 1; j++; continue;
                                }
                                break;
                            }
                            if (j < fn->insts.len
                                && fn->insts.data[j].op == IR_RETURN)
                                skip_body[j] = 1;
                            break;
                        }
                    }
                }
            }
            if (!naked) {
                if (cs_used[0]) emit_push_r(&out->text, REG_RBX);
                if (cs_used[1]) emit_push_r(&out->text, REG_R12);
                if (cs_used[2]) emit_push_r(&out->text, REG_R13);
                if (cs_used[3]) emit_push_r(&out->text, REG_RSI);
                if (cs_used[4]) emit_push_r(&out->text, REG_RDI);
                if (cs_used[5]) emit_push_r(&out->text, REG_R14);
                if (cs_used[6]) emit_push_r(&out->text, REG_R15);
            }
        }

        /* Allocate the frame.  For variadic functions this also reserves the
         * 176-byte register-save area at the bottom.  Leaf red-zone frames
         * skip the sub (prologue_stack == 0).
         * Windows commits stack a page at a time.  A single `sub` larger
         * than that skips the guard page, so touch every page first.
         * r11 and rax are not incoming argument registers. */
        if (target_current()->os == TOS_WINDOWS && prologue_stack >= 4096) {
            emit_byte(&out->text, 0x49); emit_byte(&out->text, 0x89);
            emit_byte(&out->text, 0xE3);                         /* mov r11, rsp */
            emit_mov_imm32(&out->text, REG_RAX, prologue_stack);
            emit_byte(&out->text, 0x49); emit_byte(&out->text, 0x29);
            emit_byte(&out->text, 0xC3);                         /* sub r11, rax */
            emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
            emit_byte(&out->text, 0xE0);                         /* mov rax, rsp */
            size_t probe = out->text.len;
            emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x2D);
            emit_int32(&out->text, 0x1000);                      /* sub rax, 0x1000 */
            emit_byte(&out->text, 0x80); emit_byte(&out->text, 0x38);
            emit_byte(&out->text, 0x00);                         /* cmp byte [rax], 0 */
            emit_byte(&out->text, 0x4C); emit_byte(&out->text, 0x39);
            emit_byte(&out->text, 0xD8);                         /* cmp rax, r11 */
            emit_byte(&out->text, 0x77);                         /* ja probe */
            {
                int rel = (int)probe - (int)(out->text.len + 1);
                emit_byte(&out->text, (uint8_t)rel);
            }
        }
        if (prologue_stack != 0)
            emit_sub_rsp_imm32(&out->text, prologue_stack);
        curr_rsp_delta = 0;
        size_t after_sub_rsp_pc = out->text.len;

        /* Variadic: save the incoming argument registers into the save area at
         * the bottom of the frame BEFORE the param dance clobbers them.  The
         * dance (below) pushes/pops arg regs to move them into their homes,
         * which would destroy the values we need for the save area.  rsp is
         * constant from here on, so [rsp+off] addresses the save area stably. */
        if (fn->is_variadic) {
            if (target_current()->os == TOS_WINDOWS) {
                emit_store_base_off(&out->text, REG_RBP, REG_RCX, 16);
                emit_store_base_off(&out->text, REG_RBP, REG_RDX, 24);
                emit_store_base_off(&out->text, REG_RBP, REG_R8,  32);
                emit_store_base_off(&out->text, REG_RBP, REG_R9,  40);
            } else {
                /* GP regs rdi,rsi,rdx,rcx,r8,r9 -> [rsp+0..+40]. */
                static const int va_gp_regs[6] = {
                    REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9
                };
                for (int vr = gp_reg_idx; vr < 6; vr++)
                    emit_store_rsp_off(&out->text, va_gp_regs[vr], vr * 8);
                /* FP regs: skip only when the caller set %al == 0.  The
                 * va_list may escape to a callee that va_args an SSE
                 * value, so the XMM half must be saved here. */
                emit_byte(&out->text, 0x84); /* test %al, %al */
                emit_byte(&out->text, 0xC0);
                size_t skip_xmm = emit_jcc_rel32(&out->text, 0x84); /* je */
                emit_sse_store_rsp_off(&out->text, 0, 48);
                emit_sse_store_rsp_off(&out->text, 1, 64);
                emit_sse_store_rsp_off(&out->text, 2, 80);
                emit_sse_store_rsp_off(&out->text, 3, 96);
                emit_sse_store_rsp_off(&out->text, 4, 112);
                emit_sse_store_rsp_off(&out->text, 5, 128);
                emit_sse_store_rsp_off(&out->text, 6, 144);
                emit_sse_store_rsp_off(&out->text, 7, 160);
                patch_rel32(&out->text, skip_xmm, out->text.len);
            }
        }
        if (fn->needs_apply_args)
            emit_fill_apply_args(&out->text, apply_args_rsp_off);

        /* Naked: the asm body owns every byte. Parameter homes are
         * rbp-relative slots in the *caller* frame when this function has
         * no prologue, so storing them corrupts the caller's locals. */
        if (!naked) {
        /* Incoming scalar arg → pinned slot while SysV regs still hold
         * their original values.  Stores do not clobber other arg regs.
         * Naked has no frame of its own: a store through %rbp would write
         * the caller's locals.  The asm body uses the incoming registers. */
        for (int p = 0; !naked && p < nparams; p++) {
            if (!param_home_off || param_home_off[p] == 0) continue;
            const IRInst *pi = &fn->insts.data[p];
            int w = pi->width ? pi->width : 4;
            int is_float = value_is_float_class(fn, pi->dst);
            int vecb = is_float ? value_vec_bytes(fn, pi->dst) : 0;
            if (!vecb && is_float && (w == 16 || w == 32 || w == 64)) vecb = w;
            if (arrive_reg[p] < 0) {
                /* Already living at the incoming slot — no copy. */
                if (param_home_off[p] == stack_off[p])
                    continue;
                if (is_float) {
                    if (vecb >= 16) {
                        emit_xmm_load_spill(&out->text, XMM_SCRATCH0, stack_off[p], vecb);
                        emit_xmm_store_spill(&out->text, XMM_SCRATCH0,
                                             param_home_off[p], vecb);
                    } else {
                        emit_sse_load_disp(&out->text, XMM_SCRATCH0, REG_RBP,
                                           stack_off[p], w == 4);
                        emit_sse_store_disp(&out->text, REG_RBP, XMM_SCRATCH0,
                                            param_home_off[p], w == 4);
                    }
                } else {
                    emit_load_disp(&out->text, REG_RAX, REG_RBP, stack_off[p],
                                   w, pi->is_unsigned);
                    emit_store_disp(&out->text, REG_RBP, REG_RAX,
                                    param_home_off[p], w);
                }
            } else if (arrive_is_xmm[p]) {
                if (vecb >= 16)
                    emit_xmm_store_spill(&out->text, arrive_reg[p],
                                         param_home_off[p], vecb);
                else
                    emit_sse_store_disp(&out->text, REG_RBP, arrive_reg[p],
                                        param_home_off[p], w == 4);
            } else {
                emit_store_disp(&out->text, REG_RBP, arrive_reg[p],
                                param_home_off[p], w);
            }
        }

        /* Route register-passed params directly via register moves when homes
         * are distinct (avoiding the stack push/pop dance).  Spilled reg params
         * are stored straight from their arrival register first. */
        int use_direct_reg_params = 1;
        {
            unsigned gp_dst_mask = 0, xmm_dst_mask = 0;
            for (int p = 0; p < nparams; p++) {
                if (param_home_off && param_home_off[p] != 0) continue;
                if (arrive_reg[p] < 0) continue;
                const IRInst *pi = &fn->insts.data[p];
                int is_float = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                                value_is_float_class(fn, pi->dst));
                if (arrive_is_xmm[p] != is_float) {
                    use_direct_reg_params = 0;
                    break;
                }
                if (is_float) {
                    int pdr_xmm = (ra_xmm && pi->dst >= 0 && pi->dst < ra_xmm->num_values)
                                  ? ra_xmm->reg[pi->dst] : -1;
                    if (pdr_xmm >= 0 && pdr_xmm < 16) {
                        if (xmm_dst_mask & (1u << pdr_xmm)) { use_direct_reg_params = 0; break; }
                        xmm_dst_mask |= (1u << pdr_xmm);
                    }
                } else {
                    int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                              ? ra->reg[pi->dst] : -1;
                    if (pdr >= 0 && pdr < 16) {
                        if (gp_dst_mask & (1u << pdr)) { use_direct_reg_params = 0; break; }
                        gp_dst_mask |= (1u << pdr);
                    }
                }
            }
        }

        if (use_direct_reg_params) {
            /* 1. Store spilled reg-passed params directly from arrival regs. */
            for (int p = 0; p < nparams; p++) {
                if (param_home_off && param_home_off[p] != 0) continue;
                if (arrive_reg[p] < 0) continue;
                const IRInst *pi = &fn->insts.data[p];
                if (arrive_is_xmm[p]) {
                    int pdr_xmm = (ra_xmm && pi->dst >= 0 && pi->dst < ra_xmm->num_values)
                                  ? ra_xmm->reg[pi->dst] : -1;
                    if (pdr_xmm < 0)
                        spill_if_needed_xmm(&out->text, pi->dst, arrive_reg[p],
                                             ra_xmm, gp_spill_area);
                } else {
                    int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                              ? ra->reg[pi->dst] : -1;
                    if (pdr < 0)
                        spill_if_needed(&out->text, pi->dst, arrive_reg[p], ra);
                }
            }
            /* 2. Parallel-move GP register params using RAX for cycles. */
            {
                int msrc[8], mdst[8], mn = 0;
                free(g_param_arrival);
                g_param_arrival = NULL;
                g_param_arrival_n = 0;
                int keep_arrival = 0;
                if (g_codegen_o1_mode && nparams > 0) {
                    int simple = 1;
                    for (size_t j = 0; j < fn->insts.len; j++) {
                        IROpcode op = fn->insts.data[j].op;
                        if (op == IR_PARAM || op == IR_BXOR || op == IR_BAND
                            || op == IR_BOR || op == IR_RETURN || op == IR_LABEL
                            || op == IR_DBG_VALUE)
                            continue;
                        simple = 0;
                        break;
                    }
                    keep_arrival = simple;
                }
                if (keep_arrival) {
                    g_param_arrival_n = fn->next_value_id;
                    g_param_arrival = xmalloc((size_t)(g_param_arrival_n ? g_param_arrival_n : 1) * sizeof(int));
                    for (int v = 0; v < g_param_arrival_n; v++) g_param_arrival[v] = -1;
                }
                for (int p = 0; p < nparams && mn < 8; p++) {
                    if (param_home_off && param_home_off[p] != 0) continue;
                    if (arrive_reg[p] < 0 || arrive_is_xmm[p]) continue;
                    const IRInst *pi = &fn->insts.data[p];
                    int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                              ? ra->reg[pi->dst] : -1;
                    if (pdr >= 0 && pdr != arrive_reg[p]) {
                        /* O1: a register-passed parameter that nothing reads
                         * does not need a prologue home copy (gcc -O1 leaves
                         * an unused incoming eightbyte in place). */
                        if (g_codegen_o1_mode && pi->dst >= 0 && pi->dst < nvals_f
                            && raw_uses[pi->dst] == 0)
                            continue;
                        /* RDX/RCX are codegen scratch and not allocatable.
                         * If the leaf only reads the param in bitwise ops,
                         * leave it in the incoming register and xor from
                         * there instead of copying to r10/r11. */
                        if (keep_arrival
                            && (arrive_reg[p] == REG_RDX || arrive_reg[p] == REG_RCX)
                            && pi->dst >= 0 && pi->dst < g_param_arrival_n) {
                            g_param_arrival[pi->dst] = arrive_reg[p];
                            continue;
                        }
                        msrc[mn] = arrive_reg[p];
                        mdst[mn] = pdr;
                        mn++;
                    }
                }
                int rem = mn;
                while (rem > 0) {
                    int progress = 0;
                    for (int k = 0; k < mn; k++) {
                        if (msrc[k] < 0) continue;
                        int blocked = 0;
                        for (int q = 0; q < mn; q++) {
                            if (q != k && msrc[q] == mdst[k]) { blocked = 1; break; }
                        }
                        if (!blocked) {
                            if (mdst[k] != msrc[k])
                                emit_mov_rr(&out->text, mdst[k], msrc[k]);
                            msrc[k] = -1;
                            rem--;
                            progress = 1;
                        }
                    }
                    if (!progress) {
                        for (int k = 0; k < mn; k++) {
                            if (msrc[k] >= 0) {
                                int old_s = msrc[k];
                                emit_mov_rr(&out->text, REG_RAX, old_s);
                                for (int q = 0; q < mn; q++)
                                    if (msrc[q] == old_s) msrc[q] = REG_RAX;
                                break;
                            }
                        }
                    }
                }
            }
            /* 3. Parallel-move XMM register params using XMM_SCRATCH0 for cycles. */
            {
                int msrc[16], mdst[16], mvb[16], mn = 0;
                for (int p = 0; p < nparams && mn < 16; p++) {
                    if (param_home_off && param_home_off[p] != 0) continue;
                    if (arrive_reg[p] < 0 || !arrive_is_xmm[p]) continue;
                    const IRInst *pi = &fn->insts.data[p];
                    int pdr_xmm = (ra_xmm && pi->dst >= 0 && pi->dst < ra_xmm->num_values)
                                  ? ra_xmm->reg[pi->dst] : -1;
                    if (pdr_xmm >= 0 && pdr_xmm != arrive_reg[p]) {
                        int vb = value_vec_bytes(fn, pi->dst);
                        if (!vb && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                            vb = pi->width;
                        msrc[mn] = arrive_reg[p];
                        mdst[mn] = pdr_xmm;
                        mvb[mn] = vb;
                        mn++;
                    }
                }
                int rem = mn;
                while (rem > 0) {
                    int progress = 0;
                    for (int k = 0; k < mn; k++) {
                        if (msrc[k] < 0) continue;
                        int blocked = 0;
                        for (int q = 0; q < mn; q++) {
                            if (q != k && msrc[q] == mdst[k]) { blocked = 1; break; }
                        }
                        if (!blocked) {
                            if (mdst[k] != msrc[k])
                                emit_xmm_copy(&out->text, mdst[k], msrc[k], mvb[k]);
                            msrc[k] = -1;
                            rem--;
                            progress = 1;
                        }
                    }
                    if (!progress) {
                        for (int k = 0; k < mn; k++) {
                            if (msrc[k] >= 0) {
                                int old_s = msrc[k];
                                emit_xmm_copy(&out->text, XMM_SCRATCH0, old_s, mvb[k]);
                                for (int q = 0; q < mn; q++)
                                    if (msrc[q] == old_s) msrc[q] = XMM_SCRATCH0;
                                break;
                            }
                        }
                    }
                }
            }
        } else {
            /* Fallback: push every used arg register in REVERSE param order. */
            for (int p = nparams - 1; p >= 0; p--) {
                if (param_home_off && param_home_off[p] != 0) continue;
                if (arrive_reg[p] < 0) continue;
                if (arrive_is_xmm[p]) {
                    const IRInst *pi = &fn->insts.data[p];
                    int vb = value_vec_bytes(fn, pi->dst);
                    if (!vb && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                        vb = pi->width;
                    emit_xmm_push(&out->text, arrive_reg[p], vb);
                } else {
                    emit_push_r(&out->text, arrive_reg[p]);
                }
            }
        }
        /* Load stack-passed params (and pop reg params on fallback path). */
        for (int p = 0; p < nparams; p++) {
            if (param_home_off && param_home_off[p] != 0) continue;
            const IRInst *pi = &fn->insts.data[p];
            int is_ld = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                         value_is_ld(fn, pi->dst));
            int is_float = (pi->dst >= 0 && pi->dst < fn->next_value_id &&
                            value_is_float_class(fn, pi->dst));
            if (arrive_reg[p] < 0) {
                /* Rematerialized from ABI slot — no prologue home. */
                if (ra && pi->dst >= 0 && pi->dst < ra->num_values
                    && ra->remat && ra->remat[pi->dst] == 3)
                    continue;
                /* Stack-passed arg: load from [rbp + stack_off] into home. */
                if (param_is_mem_blob(pi)) {
                    int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                              ? ra->reg[pi->dst] : -1;
                    if (pdr >= 0) {
                        emit_lea_rbp(&out->text, pdr, stack_off[p]);
                    } else {
                        emit_lea_rbp(&out->text, REG_RAX, stack_off[p]);
                        spill_if_needed(&out->text, pi->dst, REG_RAX, ra);
                    }
                    continue;
                }
                if (is_ld) {
                    /* long double: already in its 16-byte stack slot (ld_off set
                     * in the param loop); it lives in memory, not XMM — nothing
                     * to load. */
                    continue;
                }
                if (is_float) {
                    int vb = value_vec_bytes(fn, pi->dst);
                    if (!vb && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                        vb = pi->width;
                    int pdr_xmm = (ra_xmm && pi->dst >= 0 &&
                                   pi->dst < ra_xmm->num_values)
                                  ? ra_xmm->reg[pi->dst] : -1;
                    if (pdr_xmm >= 0) {
                        emit_xmm_load_spill(&out->text, pdr_xmm, stack_off[p], vb);
                    } else {
                        emit_xmm_load_spill(&out->text, XMM_SCRATCH0, stack_off[p], vb);
                        spill_if_needed_xmm(&out->text, pi->dst, XMM_SCRATCH0,
                                             ra_xmm, gp_spill_area);
                    }
                } else {
                    int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                              ? ra->reg[pi->dst] : -1;
                    if (pdr >= 0) {
                        emit_load_spill(&out->text, pdr, stack_off[p]);
                    } else {
                        emit_load_spill(&out->text, REG_RAX, stack_off[p]);
                        spill_if_needed(&out->text, pi->dst, REG_RAX, ra);
                    }
                }
                continue;
            }
            if (use_direct_reg_params) continue;
            if (is_float) {
                int vb = value_vec_bytes(fn, pi->dst);
                if (!vb && (pi->width == 16 || pi->width == 32 || pi->width == 64))
                    vb = pi->width;
                int pdr_xmm = (ra_xmm && pi->dst >= 0 &&
                               pi->dst < ra_xmm->num_values)
                              ? ra_xmm->reg[pi->dst] : -1;
                if (pdr_xmm >= 0) {
                    emit_xmm_pop(&out->text, pdr_xmm, vb);
                } else {
                    emit_xmm_pop(&out->text, XMM_SCRATCH0, vb);
                    spill_if_needed_xmm(&out->text, pi->dst, XMM_SCRATCH0,
                                         ra_xmm, gp_spill_area);
                }
            } else {
                int pdr = (ra && pi->dst >= 0 && pi->dst < ra->num_values)
                          ? ra->reg[pi->dst] : -1;
                if (pdr >= 0) {
                    emit_pop_r(&out->text, pdr);
                } else {
                    emit_pop_r(&out->text, REG_RAX);
                    spill_if_needed(&out->text, pi->dst, REG_RAX, ra);
                }
            }
        }
        } /* !naked: no caller-frame param spills */

        /* Provisional: refined below to the first instruction that belongs to
         * the body rather than to the declaration line.  At -O0 the parameters
         * are spilled to their stack slots by instructions carrying the
         * declaration's line, and those are still prologue as far as a
         * debugger is concerned — stopping before them shows uninitialized
         * parameters. */
        prologue_end_pc = out->text.len;
        int prologue_end_found = 0;

        /* ---- Per-function label + patch tables ---- */
        /* label_off[label_id] = absolute code offset where the label lands,
         * or (size_t)-1 if not yet seen. */
        int nlabels = fn->next_label_id;
        size_t *label_off = NULL;
        int *label_alias = NULL;
        if (nlabels > 0) {
            label_off = xmalloc(nlabels * sizeof(size_t));
            label_alias = xmalloc((size_t)nlabels * sizeof(int));
            for (int L = 0; L < nlabels; L++) {
                label_off[L] = (size_t)-1;
                label_alias[L] = -1;
            }
        }
        Patch *patches = NULL;
        size_t num_patches = 0, cap_patches = 0;

        #define ADD_PATCH(POFF, LBL, AFT) do { \
            if (num_patches >= cap_patches) { \
                cap_patches = cap_patches ? cap_patches * 2 : 8; \
                patches = xrealloc(patches, cap_patches * sizeof(Patch)); \
            } \
            patches[num_patches].patch_off = (POFF); \
            patches[num_patches].label = (LBL); \
            patches[num_patches].after_off = (AFT); \
            num_patches++; \
        } while (0)

        /* Multi-slot x87 stack: SSA ids in st(0)..st(depth-1).  Kept across
         * loop backedges; mirrored to ld_off homes before exit edges. */
        X87State x87;
        x87_clear(&x87);
        X87FlushStub *x87_stubs = NULL;
        int nx87_stubs = 0, cap_x87_stubs = 0;
        /* Labels that have a textual backedge (branch after the LABEL). */
        char *x87_loop_hdr = NULL;
        if (nlabels > 0) {
            int *lab_at = xmalloc((size_t)nlabels * sizeof(int));
            x87_loop_hdr = xmalloc((size_t)nlabels);
            for (int L = 0; L < nlabels; L++) {
                lab_at[L] = -1;
                x87_loop_hdr[L] = 0;
            }
            for (size_t ji = 0; ji < fn->insts.len; ji++) {
                const IRInst *in = &fn->insts.data[ji];
                if (in->op == IR_LABEL && in->imm >= 0 && in->imm < nlabels)
                    lab_at[in->imm] = (int)ji;
            }
            for (size_t ji = 0; ji < fn->insts.len; ji++) {
                const IRInst *in = &fn->insts.data[ji];
                if (in->op == IR_BR) {
                    int lab = (int)in->imm;
                    if (lab >= 0 && lab < nlabels && lab_at[lab] >= 0
                        && (int)ji > lab_at[lab])
                        x87_loop_hdr[lab] = 1;
                } else if (in->op == IR_CBR) {
                    int t = (int)in->imm, f = (int)in->b;
                    if (t >= 0 && t < nlabels && lab_at[t] >= 0
                        && (int)ji > lab_at[t])
                        x87_loop_hdr[t] = 1;
                    if (f >= 0 && f < nlabels && lab_at[f] >= 0
                        && (int)ji > lab_at[f])
                        x87_loop_hdr[f] = 1;
                }
            }
            free(lab_at);
        }

        /* After all fused_skip marks: call results whose sole remaining use
         * is an emitted ADD/SUB — keep in RAX (reorder acc += path()). */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *al = &fn->insts.data[uj];
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (al->op != IR_ADD && al->op != IR_SUB) continue;
            if (al->is_float) continue;
            IRValue ops[2] = { al->a, al->b };
            for (int oi = 0; oi < 2; oi++) {
                IRValue ov = ops[oi];
                if (ov < 0 || ov >= nvals_f || raw_uses[ov] != 1) continue;
                if (call_cbr_rax[ov]) continue;
                if (ssa_def[ov] < 0 || !value_unique_def(fn, ov)) continue;
                int ci = ssa_def[ov];
                if (skip_body[ci] || fused_skip[ci]) continue;
                if (fn->insts.data[ci].op != IR_CALL) continue;
                if (value_is_float_class(fn, ov) || value_is_ld(fn, ov))
                    continue;
                int blocked = 0;
                for (int k = ci + 1; k < (int)uj; k++) {
                    if (skip_body[k] || fused_skip[k]) continue;
                    if (fn->insts.data[k].op == IR_DBG_VALUE) continue;
                    blocked = 1;
                    break;
                }
                if (!blocked) call_cbr_rax[ov] = 1;
            }
        }

        /* cmpxchg expected must be in RAX.  When a LOAD(_PTR) of the
         * expected value is only used to form desired (ALU/COPY) and as
         * the CAS expected arg, leave that load in RAX so emit skips
         * `mov %home,%rax`.  cas_old's result already lands in RAX —
         * leave it there when the sole post-def use can read RAX. */
        char *cas_exp_rax = xmalloc(nvals_f ? nvals_f : 1);
        char *cas_old_rax = xmalloc(nvals_f ? nvals_f : 1);
        memset(cas_exp_rax, 0, nvals_f ? nvals_f : 1);
        memset(cas_old_rax, 0, nvals_f ? nvals_f : 1);
        if (g_codegen_o1_mode && nvals_f > 0) {
            for (size_t cj = 0; cj < fn->insts.len; cj++) {
                if (skip_body[cj] || fused_skip[cj]) continue;
                const IRInst *cas = &fn->insts.data[cj];
                if (!is_lock_rmw_atomic_call(cas) || !cas->call_name
                    || cas->call_nargs < 2 || !cas->call_args)
                    continue;
                const char *cn = cas->call_name;
                int is_bool = strcmp(cn, "__fakecc_cas_bool") == 0;
                int is_old = strcmp(cn, "__fakecc_cas_old") == 0;
                int is_void = strcmp(cn, "__fakecc_cas") == 0;
                if (!is_bool && !is_old && !is_void) continue;
                IRValue exp = cas->call_args[1];
                if (exp < 0 || exp >= nvals_f) continue;
                if (value_is_float_class(fn, exp) || value_is_ld(fn, exp))
                    continue;
                if (ssa_def[exp] < 0) continue;
                int def_i = ssa_def[exp];
                if (def_i >= (int)cj) continue;
                IROpcode dop = fn->insts.data[def_i].op;
                if (dop != IR_LOAD_PTR && dop != IR_LOAD) continue;
                /* Between load and CAS: only DBG and ALU/COPY that read
                 * exp into a different dst (desired = exp^imm / exp+1). */
                int blocked = 0, saw_cas_use = 0;
                for (size_t k = (size_t)def_i + 1; k < fn->insts.len; k++) {
                    if (skip_body[k] || fused_skip[k]) continue;
                    const IRInst *u = &fn->insts.data[k];
                    if (u->op == IR_DBG_VALUE || u->op == IR_LABEL)
                        continue;
                    if ((int)k == (int)cj) {
                        /* Must appear as expected exactly here. */
                        if (u->call_args && u->call_nargs >= 2
                            && u->call_args[1] == exp)
                            saw_cas_use = 1;
                        continue;
                    }
                    if ((int)k > (int)cj) {
                        /* Later uses of exp are not allowed. */
                        int hit = 0;
                        if (u->op != IR_ADDR && u->a == exp) hit = 1;
                        if (u->op != IR_CBR && u->op != IR_CALL
                            && u->op != IR_ASM && u->b == exp)
                            hit = 1;
                        if (u->op == IR_SELECT && u->c == exp) hit = 1;
                        if (u->op == IR_CALL) {
                            if (u->call_callee == exp) hit = 1;
                            for (int ak = 0; ak < u->call_nargs; ak++)
                                if (u->call_args[ak] == exp) hit = 1;
                        }
                        if (hit) { blocked = 1; break; }
                        continue;
                    }
                    /* k is between def and cas. */
                    if (u->op == IR_COPY && u->a == exp
                        && u->dst >= 0 && u->dst != exp)
                        continue;
                    if ((u->op == IR_ADD || u->op == IR_SUB
                         || u->op == IR_BAND || u->op == IR_BOR
                         || u->op == IR_BXOR)
                        && u->dst >= 0 && u->dst != exp
                        && (u->a == exp || u->b == exp))
                        continue;
                    blocked = 1;
                    break;
                }
                if (!blocked && saw_cas_use)
                    cas_exp_rax[exp] = 1;
                /* cas_old result stays in RAX when sole post-def use can
                 * consume it from there (dying xor/add into another home). */
                if (is_old && cas->dst >= 0 && cas->dst < nvals_f
                    && !value_is_float_class(fn, cas->dst)
                    && !value_is_ld(fn, cas->dst)) {
                    int post = 0, only_ok = 1, use_i = -1;
                    for (size_t k = cj + 1; k < fn->insts.len; k++) {
                        if (skip_body[k] || fused_skip[k]) continue;
                        const IRInst *u = &fn->insts.data[k];
                        if (u->op == IR_DBG_VALUE || u->op == IR_LABEL
                            || u->op == IR_BR)
                            continue;
                        int hit = 0;
                        if (u->op != IR_ADDR && u->a == cas->dst) hit = 1;
                        if (u->op != IR_CBR && u->op != IR_CALL
                            && u->op != IR_ASM && u->b == cas->dst)
                            hit = 1;
                        if (u->op == IR_SELECT && u->c == cas->dst) hit = 1;
                        if (u->op == IR_CALL) {
                            if (u->call_callee == cas->dst) hit = 1;
                            for (int ak = 0; ak < u->call_nargs; ak++)
                                if (u->call_args[ak] == cas->dst) hit = 1;
                        }
                        if (!hit) continue;
                        post++;
                        use_i = (int)k;
                        if (!(u->op == IR_BXOR || u->op == IR_BAND
                              || u->op == IR_BOR || u->op == IR_ADD
                              || u->op == IR_SUB)
                            || u->dst == cas->dst)
                            only_ok = 0;
                    }
                    if (post == 1 && only_ok && use_i >= 0)
                        cas_old_rax[cas->dst] = 1;
                }
            }
        }

        /* SSA value left in RAX for a ret_only def (no home shuttle). */
        int rax_holder = -1;

        /* Share one epilogue among multiple returns (dense switch cases). */
        int n_returns = 0, last_ret = -1, needs_ret = 0;
        if (fn->insts.len == 0) {
            needs_ret = 1;
        } else {
            IROpcode lastop = fn->insts.data[fn->insts.len - 1].op;
            if (lastop != IR_RETURN && lastop != IR_BR && lastop != IR_CBR
                && lastop != IR_BR_TABLE && lastop != IR_JMP_PTR
                && !(fn->is_naked && lastop == IR_ASM))
                needs_ret = 1;
        }
        for (size_t rj = 0; rj < fn->insts.len; rj++) {
            if (fn->insts.data[rj].op == IR_RETURN) {
                n_returns++;
                last_ret = (int)rj;
            }
        }
        int share_epi = !fn->is_naked && (n_returns + needs_ret) >= 2;
        size_t *epi_jmps = NULL;
        int n_epi_jmps = 0, cap_epi_jmps = 0;
        size_t epi_off = (size_t)-1;


        /* Spilled SSA temps used only as SIB indexes (zext(i & 3) for
         * a[i&3]): skip the and/zext/spill and rematerialize at each
         * memop from the pinned frame load.  Named O0 locals stay in
         * memory; ADD/SUB trees are not skipped. */
        sib_remat_fn = fn;
        sib_remat_def = ssa_def;
        sib_remat_alloca = alloca_off;
        sib_remat_skip = fused_skip;
        if (ra) {
            char *memo_idx = xmalloc((size_t)nvals_f);
            char *memo_addr = xmalloc((size_t)nvals_f);
            memset(memo_idx, 0, (size_t)nvals_f);
            memset(memo_addr, 0, (size_t)nvals_f);
            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                IRValue ix;
                if (skip_body[uj] || fused_skip[uj]) continue;
                ix = memop_folded_sib_idx(ir, fn, ssa_def, alloca_off,
                                          raw_uses, &fn->insts.data[uj], uj);
                if (ix < 0) continue;
                if (gp_home(ra, ix) >= 0 && gp_home(ra, ix) != REG_RSP)
                    continue;
                if (!can_remat_sib_index(fn, ssa_def, ra, alloca_off, ix))
                    continue;
                if (!value_only_used_as_sib_index(ir, fn, ssa_def, alloca_off,
                                                  raw_uses, skip_body, ix,
                                                  memo_idx, memo_addr, 0))
                    continue;
                fused_skip_sib_index_tree(fused_skip, ir, fn, ssa_def, raw_uses,
                                          skip_body, nvals_f, alloca_off, ra,
                                          memo_idx, memo_addr, ix, 0);
            }
            free(memo_idx);
            free(memo_addr);
        }

        /* SELECT of a sole-use compare: re-emit the cmp and cmov from flags
         * instead of setcc + test + cmov. */
        for (size_t uj = 0; uj < fn->insts.len; uj++) {
            const IRInst *sel = &fn->insts.data[uj];
            int ci, cop;
            if (sel->op != IR_SELECT || skip_body[uj] || fused_skip[uj]) continue;
            if (sel->c < 0 || sel->c >= nvals_f || raw_uses[sel->c] != 1) continue;
            if (!value_unique_def(fn, sel->c) || ssa_def[sel->c] < 0) continue;
            ci = ssa_def[sel->c];
            if (ci < 0 || skip_body[ci] || fused_skip[ci]) continue;
            cop = fn->insts.data[ci].op;
            if (cop != IR_EQ && cop != IR_NE && cop != IR_LT && cop != IR_LE
                && cop != IR_GT && cop != IR_GE)
                continue;
            if (fn->insts.data[ci].is_float) continue;
            /* A compare operand is safe to re-read when it is a constant, a
             * SELECT arm value, or an input to the unique def of a SELECT arm
             * (e.g. CCP `acc+x` arm still holds x for the fused cmp). */
            {
                int64_t ignore = 0;
                const IRInst *cmpi = &fn->insts.data[ci];
                int a_ok = ssa_const_imm_chain(fn, ssa_def, cmpi->a, &ignore)
                           || cmpi->a == sel->a || cmpi->a == sel->b;
                int b_ok = ssa_const_imm_chain(fn, ssa_def, cmpi->b, &ignore)
                           || cmpi->b == sel->a || cmpi->b == sel->b;
                if (!a_ok || !b_ok) {
                    IRValue arms[2];
                    arms[0] = sel->a;
                    arms[1] = sel->b;
                    for (int ai = 0; ai < 2; ai++) {
                        IRValue av = arms[ai];
                        if (av < 0 || av >= nvals_f || ssa_def[av] < 0)
                            continue;
                        if (!value_unique_def(fn, av)) continue;
                        const IRInst *arm = &fn->insts.data[ssa_def[av]];
                        if (!a_ok && (arm->a == cmpi->a || arm->b == cmpi->a
                                      || arm->c == cmpi->a))
                            a_ok = 1;
                        if (!b_ok && (arm->a == cmpi->b || arm->b == cmpi->b
                                      || arm->c == cmpi->b))
                            b_ok = 1;
                    }
                }
                if (!a_ok || !b_ok) continue;
            }
            fused_cmp_at[uj] = ci;
            fused_skip[ci] = 1;
        }

        /* Arithmetic LEA fusion (gcc -O1 style for tls / address-free adds):
         *   ADD(ADD(x,y), K) with sole-use adjacent inner -> lea K(x,y,1)
         * Width-4 only (pointer GEPs are width 8).  O1+ only.
         * Broad (non-BAND) fusion is limited to functions without pointer
         * memops — those broke stage2 GOT when fused in link.c etc. */
        /* GADDR (printf format) is fine; computed pointer memops are not. */
        int fn_no_ptr_mem = 1;
        for (size_t pj = 0; pj < fn->insts.len && fn_no_ptr_mem; pj++) {
            const IRInst *pi = &fn->insts.data[pj];
            IROpcode pop = pi->op;
            if (pop == IR_LOAD_PTR || pop == IR_STORE_PTR || pop == IR_GADDR_TLS
                || pop == IR_ADDR || pop == IR_FADDR || pop == IR_LADDR)
                fn_no_ptr_mem = 0;
            else if (pop == IR_ADD && !pi->is_float && pi->width == 8)
                fn_no_ptr_mem = 0;
        }
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add = &fn->insts.data[uj];
            int64_t kimm = 0;
            IRValue other = -1;
            int ii;
            const IRInst *inner;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (add->op != IR_ADD || add->is_float) continue;
            /* Width 4 only: width-8 ADDs are often pointer GEPs; folding those
             * as GPR lea skips the SHL/MUL that address isel still expects. */
            if (add->width != 4) continue;
            if (ssa_const_imm(fn, ssa_def, add->b, &kimm) && imm_fits_i32(kimm))
                other = add->a;
            else if (ssa_const_imm(fn, ssa_def, add->a, &kimm) && imm_fits_i32(kimm))
                other = add->b;
            else
                continue;
            if (other < 0 || other >= nvals_f || raw_uses[other] != 1)
                continue;
            if (!value_unique_def(fn, other) || ssa_def[other] < 0) continue;
            ii = ssa_def[other];
            if (skip_body[ii] || fused_skip[ii]) continue;
            /* Adjacent, or CONST-only gap in scalar-only functions. */
            if (fn_no_ptr_mem) {
                if (!cg_lea_gap_ok(fn, ii, uj)) continue;
            } else if (cg_real_delta(fn, ii, uj) != 0) {
                continue;
            }
            inner = &fn->insts.data[ii];
            if (inner->op != IR_ADD || inner->is_float) continue;
            if (inner->width != 4) continue;
            /* Inner must be a plain reg+reg add (no folded imm). */
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, inner->a, &ignore)) continue;
                if (ssa_const_imm(fn, ssa_def, inner->b, &ignore)) continue;
            }
            /* With pointer memops: keep the tls BAND-0xff gate.  Scalar-only
             * functions (bench loops) may fuse any width-4 ADD(ADD,imm). */
            if (!fn_no_ptr_mem) {
                int band_ok = 0;
                for (int side = 0; side < 2 && !band_ok; side++) {
                    IRValue v = side ? inner->b : inner->a;
                    int di;
                    const IRInst *bi;
                    int64_t mask = 0;
                    if (v < 0 || v >= nvals_f || ssa_def[v] < 0) continue;
                    di = ssa_def[v];
                    if (skip_body[di] || fused_skip[di]) continue;
                    if (cg_real_delta(fn, di, ii) != 0) continue;
                    bi = &fn->insts.data[di];
                    if (bi->op != IR_BAND || bi->is_float || bi->width != 4)
                        continue;
                    if (ssa_const_imm(fn, ssa_def, bi->b, &mask) && mask == 0xff)
                        band_ok = 1;
                    else if (ssa_const_imm(fn, ssa_def, bi->a, &mask) && mask == 0xff)
                        band_ok = 1;
                }
                if (!band_ok) continue;
            }
            fused_skip[ii] = 1;
            arith_lea_base[uj] = inner->a;
            arith_lea_idx[uj] = inner->b;
            arith_lea_sc[uj] = 0; /* *1 */
            arith_lea_disp[uj] = (int32_t)kimm;
        }
        /* lea K(x,x,sc): ADD(MUL(x,3|5|9), K) with sole-use MUL (gcc
         * -O1 folds `x*3+1` to one lea — compare_elim sink helper). */
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add, *mul;
            int64_t kimm = 0, mimm = 0;
            IRValue other = -1, xv = -1;
            int mi, sc;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (arith_lea_sc[uj] >= 0) continue;
            add = &fn->insts.data[uj];
            if (add->op != IR_ADD || add->is_float || add->width != 4) continue;
            if (ssa_const_imm(fn, ssa_def, add->b, &kimm) && imm_fits_i32(kimm))
                other = add->a;
            else if (ssa_const_imm(fn, ssa_def, add->a, &kimm) && imm_fits_i32(kimm))
                other = add->b;
            else
                continue;
            if (other < 0 || other >= nvals_f || raw_uses[other] != 1) continue;
            if (!value_unique_def(fn, other) || ssa_def[other] < 0) continue;
            mi = ssa_def[other];
            if (skip_body[mi] || fused_skip[mi]) continue;
            if (fn_no_ptr_mem) {
                if (!cg_lea_gap_ok(fn, mi, uj)) continue;
            } else if (cg_real_delta(fn, mi, uj) != 0) {
                continue;
            }
            mul = &fn->insts.data[mi];
            if (mul->op != IR_MUL || mul->is_float || mul->width != 4) continue;
            if (ssa_const_imm(fn, ssa_def, mul->b, &mimm) && mul->a >= 0)
                xv = mul->a;
            else if (ssa_const_imm(fn, ssa_def, mul->a, &mimm) && mul->b >= 0)
                xv = mul->b;
            else
                continue;
            if (mimm == 3) sc = 1;
            else if (mimm == 5) sc = 2;
            else if (mimm == 9) sc = 3;
            else continue;
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, xv, &ignore)) continue;
            }
            fused_skip[mi] = 1;
            arith_lea_base[uj] = xv;
            arith_lea_idx[uj] = xv;
            arith_lea_sc[uj] = sc;
            arith_lea_disp[uj] = (int32_t)kimm;
        }
        /* lea (x,x,1): standalone `x+x` / strength-reduced `x<<1`. */
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (arith_lea_sc[uj] >= 0) continue;
            add = &fn->insts.data[uj];
            if (add->op != IR_ADD || add->is_float || add->width != 4) continue;
            if (add->a < 0 || add->a != add->b) continue;
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, add->a, &ignore)) continue;
            }
            arith_lea_base[uj] = add->a;
            arith_lea_idx[uj] = add->a;
            arith_lea_sc[uj] = 0; /* *1 → x+x */
            arith_lea_disp[uj] = 0;
        }
        /* lea (a,b,1): sole-use a+b into ADD whose other op is BXOR(a,b)
         * (gcc -O1 sroa: xor; lea(a,b); add). */
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add, *outer, *xr;
            IRValue oth_v = -1;
            int oi = -1;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (arith_lea_sc[uj] >= 0) continue;
            add = &fn->insts.data[uj];
            if (add->op != IR_ADD || add->is_float || add->width != 4) continue;
            if (add->a < 0 || add->b < 0 || add->a == add->b) continue;
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, add->a, &ignore)) continue;
                if (ssa_const_imm(fn, ssa_def, add->b, &ignore)) continue;
            }
            if (add->dst < 0 || add->dst >= nvals_f || raw_uses[add->dst] != 1)
                continue;
            for (size_t ui = uj + 1; ui < fn->insts.len && ui < uj + 8; ui++) {
                if (skip_body[ui] || fused_skip[ui]) continue;
                outer = &fn->insts.data[ui];
                if (outer->op == IR_ADD && !outer->is_float
                    && outer->width == add->width
                    && (outer->a == add->dst || outer->b == add->dst)) {
                    oi = (int)ui;
                    oth_v = (outer->a == add->dst) ? outer->b : outer->a;
                    break;
                }
                break;
            }
            if (oi < 0 || oth_v < 0 || oth_v >= nvals_f) continue;
            if (!value_unique_def(fn, oth_v) || ssa_def[oth_v] < 0) continue;
            xr = &fn->insts.data[ssa_def[oth_v]];
            if (xr->op != IR_BXOR || xr->is_float || xr->width != add->width)
                continue;
            if (!((xr->a == add->a && xr->b == add->b)
                  || (xr->a == add->b && xr->b == add->a)))
                continue;
            if (!cg_lea_gap_ok(fn, (int)uj, (size_t)oi)
                && cg_real_delta(fn, (int)uj, (size_t)oi) > 2)
                continue;
            arith_lea_base[uj] = add->a;
            arith_lea_idx[uj] = add->b;
            arith_lea_sc[uj] = 0; /* *1 → a+b */
            arith_lea_disp[uj] = 0;
        }
        /* (acc+x) ^ (x+x|x<<1): plan ADD-side fusion so the accumulate
         * lands in the BXOR dst home (avoids mov+add into a temp). */
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add, *bx, *lea_in;
            IRValue xor_oth = -1;
            int bxi = -1, lea_i = -1;
            int64_t sh = 0;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (arith_lea_sc[uj] >= 0) continue;
            add = &fn->insts.data[uj];
            if (add->op != IR_ADD || add->is_float) continue;
            if (add->width != 4 && add->width != 8) continue;
            if (add->dst < 0 || add->dst >= nvals_f || raw_uses[add->dst] != 1)
                continue;
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, add->a, &ignore)) continue;
                if (ssa_const_imm(fn, ssa_def, add->b, &ignore)) continue;
            }
            for (size_t ui = uj + 1; ui < fn->insts.len && ui < uj + 12; ui++) {
                if (skip_body[ui] || fused_skip[ui]) continue;
                bx = &fn->insts.data[ui];
                if (bx->op == IR_BXOR && !bx->is_float
                    && (bx->a == add->dst || bx->b == add->dst)) {
                    bxi = (int)ui;
                    xor_oth = (bx->a == add->dst) ? bx->b : bx->a;
                    break;
                }
                /* Gap may only hold the lea def of the other xor operand. */
                if (bx->op == IR_ADD || bx->op == IR_SHL || bx->op == IR_MUL)
                    continue;
                break;
            }
            if (bxi < 0 || xor_oth < 0 || xor_oth >= nvals_f) continue;
            if (raw_uses[xor_oth] != 1) continue;
            if (!value_unique_def(fn, xor_oth) || ssa_def[xor_oth] < 0) continue;
            lea_i = ssa_def[xor_oth];
            if (lea_i < 0 || (size_t)lea_i == uj) continue;
            if (skip_body[lea_i] || fused_skip[lea_i]) continue;
            if (!cg_lea_gap_ok(fn, (int)uj, (size_t)bxi)
                && cg_real_delta(fn, (int)uj, (size_t)bxi) > 2)
                continue;
            lea_in = &fn->insts.data[lea_i];
            if (lea_in->is_float || (lea_in->width != 4 && lea_in->width != 8))
                continue;
            if (lea_in->width != add->width) continue;
            if (lea_in->op == IR_ADD && lea_in->a == lea_in->b
                && lea_in->a >= 0) {
                /* ok: x+x */
            } else if (lea_in->op == IR_SHL && lea_in->a >= 0
                       && ssa_const_imm(fn, ssa_def, lea_in->b, &sh)
                       && sh == 1) {
                /* ok: x<<1 */
            } else {
                continue;
            }
            /* Prefer fusing from the accumulate ADD, not the lea ADD.
             * Skip the lea def so a earlier lea emit cannot steal the BXOR. */
            acc_lea_bxor_at[uj] = bxi;
            fused_skip[lea_i] = 1;
        }
        /* lea disp(base, index, 2): `acc + (q+q)` or `acc + (q<<1)`. */
        for (size_t uj = 0; g_codegen_o1_mode && uj < fn->insts.len; uj++) {
            const IRInst *add;
            IRValue other = -1, base = -1, idx = -1;
            int ii = -1;
            const IRInst *inner;
            if (skip_body[uj] || fused_skip[uj]) continue;
            if (arith_lea_sc[uj] >= 0) continue;
            add = &fn->insts.data[uj];
            if (add->op != IR_ADD || add->is_float || add->width != 4) continue;
            /* Neither operand may be an immediate. */
            {
                int64_t ignore = 0;
                if (ssa_const_imm(fn, ssa_def, add->a, &ignore)) continue;
                if (ssa_const_imm(fn, ssa_def, add->b, &ignore)) continue;
            }
            for (int side = 0; side < 2; side++) {
                IRValue cand = side ? add->b : add->a;
                IRValue oth = side ? add->a : add->b;
                if (cand < 0 || cand >= nvals_f || raw_uses[cand] != 1) continue;
                if (!value_unique_def(fn, cand) || ssa_def[cand] < 0) continue;
                ii = ssa_def[cand];
                if (skip_body[ii] || fused_skip[ii]) continue;
                if (!cg_lea_gap_ok(fn, ii, uj)) continue;
                inner = &fn->insts.data[ii];
                if (inner->is_float || inner->width != 4) continue;
                if (inner->op == IR_ADD && inner->a == inner->b
                    && inner->a >= 0) {
                    base = oth;
                    idx = inner->a;
                    other = cand;
                    break;
                }
                if (inner->op == IR_SHL && inner->a >= 0) {
                    int64_t sh = 0;
                    if (ssa_const_imm(fn, ssa_def, inner->b, &sh) && sh == 1) {
                        base = oth;
                        idx = inner->a;
                        other = cand;
                        break;
                    }
                }
                if (inner->op == IR_MUL && !inner->is_float) {
                    int64_t m = 0;
                    if (ssa_const_imm(fn, ssa_def, inner->b, &m) && m == 2
                        && inner->a >= 0) {
                        base = oth;
                        idx = inner->a;
                        other = cand;
                        break;
                    }
                    if (ssa_const_imm(fn, ssa_def, inner->a, &m) && m == 2
                        && inner->b >= 0) {
                        base = oth;
                        idx = inner->b;
                        other = cand;
                        break;
                    }
                }
            }
            if (other < 0 || base < 0 || idx < 0 || ii < 0) continue;
            fused_skip[ii] = 1;
            arith_lea_base[uj] = base;
            arith_lea_idx[uj] = idx;
            arith_lea_sc[uj] = 1; /* *2 */
            arith_lea_disp[uj] = 0;
            /* Quotient only feeds this lea via fused ADD(q,q)/SHL/MUL*2:
             * keep magic-div result in %rax and use it as the lea index. */
            if (idx >= 0 && idx < nvals_f && value_unique_def(fn, idx)
                && ssa_def[idx] >= 0) {
                const IRInst *qd = &fn->insts.data[ssa_def[idx]];
                if (qd->op == IR_DIV && !qd->is_float && qd->width == 4)
                    div_lea_rax[idx] = 1;
            }
        }
        /* ---- Instruction loop ---- */
        int vec16_live_off = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *inst = &fn->insts.data[j];
            /* Naked bodies are the asm the user wrote. A compiler-inserted
             * zeroing or return would land in the caller's frame or after
             * the asm ret. */
            if (fn->is_naked && inst->op != IR_ASM)
                continue;
            if (inst->op == IR_DBG_VALUE) {
                /* Emits no code — it only records where a source variable
                 * lives from this point in the instruction stream on. */
                if (want_debug && inst->imm >= 0 &&
                    (size_t)inst->imm < fn->num_dbg_vars) {
                    if (num_dbg_obs >= cap_dbg_obs) {
                        cap_dbg_obs = cap_dbg_obs ? cap_dbg_obs * 2 : 8;
                        dbg_obs = xrealloc(dbg_obs, cap_dbg_obs * sizeof(DbgObs));
                    }
                    dbg_obs[num_dbg_obs].var = inst->imm;
                    dbg_obs[num_dbg_obs].value = (inst->d == 2) ? -1 : inst->a;
                    dbg_obs[num_dbg_obs].addr_slot = (inst->d == 1) ? inst->b : -1;
                    dbg_obs[num_dbg_obs].pc = out->text.len;
                    dbg_obs[num_dbg_obs].is_const = (inst->d == 2);
                    dbg_obs[num_dbg_obs].const_imm = (inst->d == 2) ? inst->float_imm : 0;
                    num_dbg_obs++;
                }
                continue;
            }
            /* Naked emits only the user's asm.  An implicit `return 0`
             * (IR_CONST of 0) and the param spill would otherwise land
             * after `ret` or in the caller's frame. */
            if (fn->is_naked && inst->op != IR_ASM)
                continue;
            if (skip_body[j] || fused_skip[j]) {
                /* Fused-away consumer of a call-kept RAX: park into home so
                 * a later ensure_reg does not read an unwritten slot (stage2
                 * OOM/SIGSEGV from bogus sizes/pointers). */
                if (rax_holder >= 0) {
                    const IRInst *sk = inst;
                    int uses = 0;
                    if (sk->op != IR_ADDR && sk->a == rax_holder) uses = 1;
                    else if (sk->op != IR_CBR && sk->op != IR_CALL && sk->op != IR_ASM
                             && sk->b == rax_holder)
                        uses = 1;
                    else if ((sk->op == IR_RETURN || sk->op == IR_SELECT)
                             && sk->c == rax_holder)
                        uses = 1;
                    else if (sk->op == IR_CALL && sk->call_args) {
                        for (int ak = 0; ak < sk->call_nargs; ak++)
                            if (sk->call_args[ak] == rax_holder) {
                                uses = 1; break;
                            }
                    }
                    if (uses) {
                        int h = gp_home(ra, rax_holder);
                        if (h >= 0 && h != REG_RAX)
                            emit_mov_rr(&out->text, h, REG_RAX);
                        else if (h < 0)
                            spill_if_needed(&out->text, rax_holder, REG_RAX, ra);
                        rax_holder = -1;
                    }
                }
                continue;
            }
            {
                int fold_off = 0;
                IRValue dummy_b = -1, dummy_idx = -1;
                /* Skip pure values that never need a register: folded
                 * [rbp+off] addresses and immediates encoded in ALU.  Do
                 * not skip COPY: mem2reg pointer selects are copies. */
                if (inst->dst >= 0 && inst->dst < fn->next_value_id && !needed[inst->dst]) {
                    /* Still emit IR_ADDR if any IR_ASM takes it as an operand:
                     * asm lowering uses ensure_reg/lea on the address SSA and
                     * cannot consume a folded [rbp+off] the way LOAD_PTR can. */
                    int addr_used_by_asm = 0;
                    if (inst->op == IR_ADDR) {
                        for (size_t uj = 0; uj < fn->insts.len; uj++) {
                            const IRInst *u = &fn->insts.data[uj];
                            if (u->op != IR_ASM) continue;
                            for (int k = 0; k < u->call_nargs; k++) {
                                if (u->call_args[k] == inst->dst) {
                                    addr_used_by_asm = 1;
                                    break;
                                }
                            }
                            if (addr_used_by_asm) break;
                        }
                    }
                    if (inst->op == IR_ADDR
                        && !addr_used_by_asm
                        && fold_ptr_off(fn, ssa_def, alloca_off, inst->dst, &fold_off, 0))
                        continue;
                    /* ADDR→COPY for compound-literal field stores only. */
                    if (is_foldable_addr_copy(fn, ssa_def, inst))
                        continue;
                    if (inst->op == IR_CONST && !inst->is_float && !value_is_ld(fn, inst->dst)) {
                        /* Nothing reads this constant.  DCE kept it so the
                         * source line still has a PC.  A nop (not a mov)
                         * does not take a register, and it is emitted with
                         * or without -g. */
                        if (inst->dst >= 0 && inst->dst < nvals_f
                            && raw_uses[inst->dst] == 0 && inst->loc.line > 0) {
                            if (want_debug && inst->loc.file) {
                                if (!prologue_end_found
                                    && inst->loc.line != fn->loc.line) {
                                    prologue_end_pc = out->text.len;
                                    prologue_end_found = 1;
                                }
                                emit_module_add_dbg_line(out, inst->loc.file,
                                                         inst->loc.line,
                                                         inst->loc.col,
                                                         out->text.len);
                            }
                            emit_byte(&out->text, 0x90);
                        }
                        continue;
                    }
                    /* Local GADDR folded into R_X86_64_32S at the dereference. */
                    if (inst->op == IR_GADDR) {
                        const char *gn = inst->call_name;
                        if (gn && gaddr_is_local_abs(ir, gn))
                            continue;
                    }
                    /* Local-Exec TLS folded into %fs:tpoff at the dereference. */
                    if (inst->op == IR_GADDR_TLS && g_tls_local_exec) {
                        const char *gn = inst->call_name;
                        int gs = -1;
                        if (gn && tls_le_ok(out, gn, &gs))
                            continue;
                    }
                    /* A GEP stride multiply or the extend feeding it, consumed
                     * by a folded [rbp+disp].  COPY is not skipped: mem2reg
                     * pointer selects are copies. */
                    if (inst->op == IR_MUL || inst->op == IR_SEXT
                        || inst->op == IR_ZEXT)
                        continue;
                    /* Frame LOAD_PTR fused into a later SEXT (movsxd [rbp]). */
                    if (inst->op == IR_LOAD_PTR || inst->op == IR_LOAD)
                        continue;
                    if (inst->op == IR_ADD
                        && (fold_ptr_off(fn, ssa_def, alloca_off, inst->dst, &fold_off, 0)
                            || classify_ptr_addr(fn, ssa_def, alloca_off, inst->dst,
                                                 &dummy_b, &dummy_idx,
                                                 &fold_off, &fold_off) != AF_NONE))
                        continue;
                }
                /* Skip a frame load consumed only by the next fused SEXT. */
                if ((inst->op == IR_LOAD_PTR || inst->op == IR_LOAD)
                    && j + 1 < fn->insts.len) {
                    const IRInst *nx = &fn->insts.data[j + 1];
                    if (nx->op == IR_SEXT && nx->a == inst->dst
                        && sext_folds_frame_load(fn, ssa_def, alloca_off,
                                                 raw_uses, nx, NULL, NULL))
                        continue;
                }
            }
            if (want_debug && inst->loc.file && inst->loc.line > 0 &&
                inst->op != IR_PARAM && inst->op != IR_ALLOCA) {
                if (!prologue_end_found && inst->loc.line != fn->loc.line) {
                    prologue_end_pc = out->text.len;
                    prologue_end_found = 1;
                }
                emit_module_add_dbg_line(out, inst->loc.file, inst->loc.line,
                                         inst->loc.col, out->text.len);
            }
            if (inst->op != IR_VADD && inst->op != IR_VSUB && inst->op != IR_VMUL
                && inst->op != IR_VDIV && inst->op != IR_VBAND && inst->op != IR_VBOR
                && inst->op != IR_VBXOR) {
                vec16_live_off = 0;
            }
            /* Pick the register file by class: float values live in XMM,
             * everything else in the GP file.  `dr` is the destination's home
             * register (GP code or XMM code) or -1 if spilled. */
            int dr;
            if (value_is_float_class(fn, inst->dst)) {
                dr = (ra_xmm && inst->dst >= 0 && inst->dst < ra_xmm->num_values)
                     ? ra_xmm->reg[inst->dst] : -1;
            } else {
                dr = (ra && inst->dst >= 0 && inst->dst < ra->num_values)
                     ? ra->reg[inst->dst] : -1;
            }
            /* Only ALU ops that stage through finish_gp_dst/isel_arith honor
             * dr=RAX safely.  CONST/SEXT/COPY coalescing can leave the value
             * in its true home while still setting rax_holder (sizeof). */
            /* Last def of a ret_only value: keep the result in RAX.
             * Also the first ADD/SUB of a chain while RAX is free, so
             * `lea 0x1(%rdi),%eax` starts the acc (gcc combine_stack work). */
            int leave_in_rax = 0;
            if (inst->dst >= 0 && inst->dst < nvals_f && ret_only[inst->dst]
                && (inst->op == IR_ADD || inst->op == IR_SUB
                    || inst->op == IR_BAND || inst->op == IR_BOR
                    || inst->op == IR_BXOR || inst->op == IR_MUL
                    || inst->op == IR_NEG || inst->op == IR_BNOT
                    || inst->op == IR_SHL || inst->op == IR_SHR
                    || inst->op == IR_ROL
                    || inst->op == IR_EQ || inst->op == IR_NE
                    || inst->op == IR_LT || inst->op == IR_LE
                    || inst->op == IR_GT || inst->op == IR_GE)) {
                if (ssa_def[inst->dst] == (int)j)
                    leave_in_rax = 1;
                else if (rax_holder < 0
                         && (inst->op == IR_ADD || inst->op == IR_SUB))
                    leave_in_rax = 1;
            }
            /* LOAD of cmpxchg expected: materialize directly into RAX. */
            if (!leave_in_rax && inst->dst >= 0 && inst->dst < nvals_f
                && cas_exp_rax[inst->dst]
                && ssa_def[inst->dst] == (int)j
                && (inst->op == IR_LOAD_PTR || inst->op == IR_LOAD))
                leave_in_rax = 1;
            /* Do not park expected out of RAX just before the CAS that
             * needs it there — cmpxchg then consumes/clobbers RAX. */
            int cas_keeps_exp = 0;
            if (inst->op == IR_CALL && is_lock_rmw_atomic_call(inst)
                && inst->call_name && inst->call_nargs >= 2 && inst->call_args
                && rax_holder >= 0
                && inst->call_args[1] == rax_holder) {
                const char *cn = inst->call_name;
                if (strcmp(cn, "__fakecc_cas") == 0
                    || strcmp(cn, "__fakecc_cas_bool") == 0
                    || strcmp(cn, "__fakecc_cas_old") == 0)
                    cas_keeps_exp = 1;
            }
            g_rax_holder = rax_holder;
            if (leave_in_rax)
                dr = REG_RAX; /* finish_gp_dst is a no-op into RAX */
            else if (inst->op != IR_RETURN && inst->op != IR_CBR
                     /* ADD/SUB on other homes must not park a ret_only acc
                      * still living in RAX (combine_stack work: add $3,%edi
                      * while the running xor stays in %eax). */
                     && inst->op != IR_ADD && inst->op != IR_SUB
                     && !((inst->op == IR_BAND || inst->op == IR_BOR
                           || inst->op == IR_BXOR)
                          && (rax_holder == inst->a || rax_holder == inst->b))
                     && !cas_keeps_exp) {
                /* About to clobber RAX: park call-kept value into its home. */
                if (rax_holder >= 0) {
                    int h = gp_home(ra, rax_holder);
                    if (h >= 0 && h != REG_RAX)
                        emit_mov_rr(&out->text, h, REG_RAX);
                    else if (h < 0)
                        spill_if_needed(&out->text, rax_holder, REG_RAX, ra);
                    rax_holder = -1;
                }
            }

            switch (inst->op) {

            case IR_CONST: {
                if (value_is_ld(fn, inst->dst)) {
                    /* long double constant: loaded from .rodata at each use
                     * via fldt .LC(%rip).  No frame materialization. */
                } else if (inst->is_float) {
                    /* Float constant: bit pattern in float_imm.  Materialize via
                     * RAX (movabs) then movq into the XMM file. */
                    if (dr >= 0) {
                        emit_float_const(&out->text, dr, inst->float_imm);
                    } else {
                        emit_float_const(&out->text, XMM_SCRATCH0, inst->float_imm);
                        spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                            ra_xmm, gp_spill_area);
                    }
                } else if (inst->dst >= 0 && inst->dst < nvals_f
                           && ret_only[inst->dst]) {
                    /* Rematerialize at RETURN (after printf may clobber). */
                    break;
                } else if (ra && inst->dst >= 0 && inst->dst < ra->num_values
                           && ra->remat && ra->remat[inst->dst]
                           && (dr < 0 || dr == REG_RSP)
                           && ra->spill_slot[inst->dst] < 0) {
                    /* Remat-only CONST (pin-skipped / call remat): materialize
                     * at uses via ensure_reg, not here. */
                    break;
                } else if (dr >= 0) {
                    if (inst->width > 0 && inst->width <= 4)
                        emit_mov_imm32(&out->text, dr, (int32_t)inst->imm);
                    else
                        emit_mov_imm64(&out->text, dr, inst->imm);
                } else {
                    if (inst->width > 0 && inst->width <= 4)
                        emit_mov_imm32(&out->text, REG_RAX, (int32_t)inst->imm);
                    else
                        emit_mov_imm64(&out->text, REG_RAX, inst->imm);
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                }
                break;
            }

            case IR_ADDO:
            case IR_SUBO:
            case IR_MULO:
                isel_ovf(&out->text, inst, fn, ssa_def, ra, alloca_off, dr,
                         ovf_keep_flags[j], ovf_wrap_off[j], ovf_wrap_w[j]);
                break;

            case IR_ADD: {
                /* &global + imm → lea imm(sym)(%rip) (gcc ivsr end pointer). */
                if (g_codegen_o1_mode && !inst->is_float
                    && (inst->width == 8 || inst->width == 0)) {
                    int64_t gimm = 0;
                    IRValue gop = -1;
                    if (ssa_const_imm(fn, ssa_def, inst->b, &gimm)
                        && imm_fits_i32(gimm)
                        && peel_gaddr_name(fn, ssa_def, inst->a))
                        gop = inst->a;
                    else if (ssa_const_imm(fn, ssa_def, inst->a, &gimm)
                             && imm_fits_i32(gimm)
                             && peel_gaddr_name(fn, ssa_def, inst->b))
                        gop = inst->b;
                    if (gop >= 0) {
                        const char *gn = peel_gaddr_name(fn, ssa_def, gop);
                        if (gn && gaddr_is_local_abs(ir, gn)) {
                            int gsym = emit_module_find_symbol(out, gn);
                            if (gsym >= 0
                                && out->syms[gsym].shndx != SECT_UNDEF) {
                                int dst_gp = dr >= 0 ? dr : REG_RAX;
                                size_t patch = emit_lea_rip(&out->text, dst_gp);
                                emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                      gsym,
                                                      (int32_t)gimm - 4);
                                if (dr < 0)
                                    spill_if_needed(&out->text, inst->dst,
                                                    REG_RAX, ra);
                                else if (dr != dst_gp)
                                    emit_mov_rr(&out->text, dr, dst_gp);
                                spill_if_needed(&out->text, inst->dst,
                                                dr >= 0 ? dr : dst_gp, ra);
                                break;
                            }
                        }
                    }
                }
                if (g_codegen_o1_mode && j < ninst_f && acc_lea_bxor_at[j] >= 0
                    && !fused_skip[acc_lea_bxor_at[j]]) {
                    size_t bxi = (size_t)acc_lea_bxor_at[j];
                    const IRInst *bx = &fn->insts.data[bxi];
                    IRValue xor_oth = (bx->a == inst->dst) ? bx->b : bx->a;
                    int lea_i = (xor_oth >= 0 && xor_oth < nvals_f)
                                ? ssa_def[xor_oth] : -1;
                    const IRInst *lea_in = (lea_i >= 0)
                                          ? &fn->insts.data[lea_i] : NULL;
                    int width = inst->width > 0 ? inst->width : 8;
                    int bx_dr = gp_home(ra, bx->dst);
                    int acc_r = bx_dr >= 0 ? bx_dr
                                          : (dr >= 0 ? dr : REG_RAX);
                    IRValue keep = inst->a, addv = inst->b;
                    int kh = gp_home(ra, keep), ah = gp_home(ra, addv);
                    IRValue idx_v = -1;
                    int idx_r, scratch, add_r;
                    if (lea_in) {
                        if (lea_in->op == IR_ADD)
                            idx_v = lea_in->a;
                        else
                            idx_v = lea_in->a; /* SHL */
                    }
                    /* Prefer the operand already in acc_r as the in-place
                     * base (loop-carried acc). */
                    if (ah == acc_r && kh != acc_r) {
                        IRValue tv = keep; keep = addv; addv = tv;
                        int th = kh; kh = ah; ah = th;
                    }
                    if (kh != acc_r) {
                        if (remat_sole_frame_load(&out->text, fn, ssa_def,
                                                  alloca_off, keep, acc_r))
                            ;
                        else
                            ensure_reg(&out->text, keep, acc_r, ra);
                    }
                    add_r = ah;
                    if (add_r < 0 || add_r == acc_r) {
                        add_r = pick_gp_scratch(ra, acc_r,
                                                idx_v >= 0 ? gp_home(ra, idx_v)
                                                           : -1,
                                                bx_dr);
                        ensure_reg(&out->text, addv, add_r, ra);
                    }
                    emit_arith_rr_w(&out->text, 0x01, acc_r, add_r, width);
                    idx_r = idx_v >= 0 ? gp_home(ra, idx_v) : -1;
                    if (idx_r < 0) {
                        idx_r = pick_gp_scratch(ra, acc_r, add_r, bx_dr);
                        if (idx_v >= 0)
                            ensure_reg(&out->text, idx_v, idx_r, ra);
                    }
                    scratch = pick_gp_scratch(ra, acc_r, idx_r, add_r);
                    if (scratch == acc_r || scratch == idx_r)
                        scratch = pick_gp_scratch(ra, acc_r, idx_r, -1);
                    if (emit_lea_sib(&out->text, scratch, idx_r, idx_r, 0, 0,
                                     width)) {
                        emit_arith_rr_w(&out->text, 0x31, acc_r, scratch,
                                        width);
                        if (bx_dr >= 0 && bx_dr != acc_r)
                            emit_mov_rr(&out->text, bx_dr, acc_r);
                        spill_if_needed(&out->text, bx->dst,
                                        bx_dr >= 0 ? bx_dr : acc_r, ra);
                        if (lea_i >= 0) fused_skip[lea_i] = 1;
                        fused_skip[bxi] = 1;
                        break;
                    }
                    /* lea refused — fall through to ordinary ADD. */
                }
                if (j < ninst_f && arith_lea_sc[j] >= 0) {
                    int width = inst->width > 0 ? inst->width : 8;
                    int dst_gp = dr >= 0 ? dr : REG_RAX;
                    IRValue bv = arith_lea_base[j];
                    IRValue iv = arith_lea_idx[j];
                    int br = gp_home(ra, bv);
                    int idxr = gp_home(ra, iv);
                    int sc = arith_lea_sc[j];
                    int32_t disp = arith_lea_disp[j];
                    size_t lea_bxor_at = (size_t)-1;
                    IRValue lea_bxor_dst = -1;
                    IRValue lea_bxor_other = -1;
                    int lea_bxor_dr = -1;
                    if (iv >= 0 && iv < nvals_f && div_lea_rax[iv])
                        idxr = REG_RAX;
                    /* Sole-use lea into BXOR: emit lea+xor like gcc strength
                     * (lea edx; xor eax,edx) and fused_skip the BXOR. */
                    if (g_codegen_o1_mode && disp == 0
                        && inst->dst >= 0 && inst->dst < nvals_f
                        && raw_uses[inst->dst] == 1) {
                        for (size_t ui = j + 1; ui < fn->insts.len
                             && ui < j + 8; ui++) {
                            if (skip_body[ui] || fused_skip[ui]) continue;
                            const IRInst *u = &fn->insts.data[ui];
                            if (u->op == IR_BXOR && !u->is_float
                                && (u->a == inst->dst || u->b == inst->dst)) {
                                lea_bxor_at = ui;
                                lea_bxor_dst = u->dst;
                                lea_bxor_other = (u->a == inst->dst) ? u->b
                                                                     : u->a;
                                lea_bxor_dr = gp_home(ra, u->dst);
                                if (lea_bxor_dr >= 0 && lea_bxor_dr != br
                                    && lea_bxor_dr != idxr)
                                    dst_gp = lea_bxor_dr;
                                else if (dr >= 0 && dr == br)
                                    dst_gp = pick_gp_scratch(ra, br, idxr,
                                                             lea_bxor_dr);
                                break;
                            }
                            break;
                        }
                    }
                    if (br < 0) {
                        br = pick_gp_scratch(ra, dst_gp, idxr, -1);
                        ensure_reg(&out->text, bv, br, ra);
                    }
                    if (idxr < 0) {
                        idxr = pick_gp_scratch(ra, dst_gp, br, -1);
                        ensure_reg(&out->text, iv, idxr, ra);
                    }
                    if (emit_lea_sib(&out->text, dst_gp, br, idxr, sc, disp, width)) {
                        if (lea_bxor_at != (size_t)-1) {
                            int oth = gp_home(ra, lea_bxor_other);
                            if (oth < 0) {
                                oth = pick_gp_scratch(ra, dst_gp, br, idxr);
                                ensure_reg(&out->text, lea_bxor_other, oth, ra);
                            }
                            emit_arith_rr_w(&out->text, 0x31, dst_gp, oth,
                                            width);
                            fused_skip[lea_bxor_at] = 1;
                            if (lea_bxor_dr >= 0 && lea_bxor_dr != dst_gp)
                                emit_mov_rr(&out->text, lea_bxor_dr, dst_gp);
                            spill_if_needed(&out->text, lea_bxor_dst,
                                            lea_bxor_dr >= 0 ? lea_bxor_dr
                                                             : dst_gp,
                                            ra);
                            break;
                        }
                        if (dr >= 0 && dr != dst_gp)
                            emit_mov_rr(&out->text, dr, dst_gp);
                        spill_if_needed(&out->text, inst->dst,
                                        dr >= 0 ? dr : dst_gp, ra);
                        break;
                    }
                    /* Fall through to ordinary ADD if lea encoding refused. */
                }
                IRValue li = -1;
                int lsc = 0;
                const char *ln = NULL;
                if (match_lea_local_gep(ir, fn, ssa_def, inst, &li, &lsc, &ln)) {
                    int dst_gp = dr >= 0 ? dr : REG_RAX;
                    int idx_r = li >= 0 ? ensure_index(&out->text, li, ra) : -1;
                    int gsym = emit_module_find_symbol(out, ln);
                    if (gsym >= 0 && out->syms[gsym].shndx != SECT_UNDEF) {
                        size_t patch = emit_lea_abs32(
                            &out->text, dst_gp, idx_r, lsc);
                        emit_module_add_reloc(out, patch, R_X86_64_32S,
                                              gsym, 0);
                        if (dr < 0)
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        break;
                    }
                }
            }
                /* fall through */
            case IR_SUB:
            case IR_BAND:
            case IR_BOR:
            case IR_BXOR:
                if ((inst->op == IR_ADD || inst->op == IR_SUB)
                    && (rax_holder == inst->a || rax_holder == inst->b)
                    && !(j < ninst_f && carry_hi_at[j] >= 0)) {
                    /* Call result still in RAX.  Prefer in-place
                     * `add %eax, %dst` when the other operand already lives
                     * in the result home (reorder acc += path()).  Otherwise
                     * park RAX into the call-result home and fall through to
                     * normal isel — avoid ensure_reg clobbering RAX while
                     * materializing `other`. */
                    int width = inst->width > 0 ? inst->width : 8;
                    IRValue vh = rax_holder;
                    IRValue other = (vh == inst->a) ? inst->b : inst->a;
                    if (ssa_def[vh] >= 0) {
                        int cw = fn->insts.data[ssa_def[vh]].width;
                        if (cw > 0 && cw <= 4 && width > 4)
                            width = 4;
                    }
                    int oh = gp_home(ra, other);
                    /* (1) other already in result home: `add %eax, %dst`.
                     * (2) result home is the retreg: `add %other, %eax`
                     *     (gcc shrink_wrap: a + sink(a) keeps eax). */
                    int in_place = (inst->op == IR_ADD && dr >= 0 && oh == dr);
                    int keep_ret = (inst->op == IR_ADD && dr >= 0
                                    && dr == REG_RAX && oh >= 0
                                    && oh != REG_RAX);
                    if (in_place) {
                        emit_arith_rr_w(&out->text, 0x01, dr, REG_RAX, width);
                        finish_gp_dst(&out->text, dr, dr, inst->dst, ra, width,
                                      inst->is_unsigned);
                        rax_holder = -1;
                        break;
                    }
                    if (keep_ret) {
                        emit_arith_rr_w(&out->text, 0x01, REG_RAX, oh, width);
                        finish_gp_dst(&out->text, REG_RAX, dr, inst->dst, ra,
                                      width, inst->is_unsigned);
                        rax_holder = -1;
                        break;
                    }
                    /* Not a safe in-place shape: materialize call result to
                     * its GP home, then let normal isel consume it.  But a
                     * cmpxchg-expected load left in RAX must stay there for
                     * the following CAS (`lea 1(%rax),%dst` via isel). */
                    if (!(vh >= 0 && vh < nvals_f && cas_exp_rax[vh])) {
                        int h = gp_home(ra, vh);
                        if (h >= 0 && h != REG_RAX)
                            emit_mov_rr(&out->text, h, REG_RAX);
                        else if (h < 0)
                            spill_if_needed(&out->text, vh, REG_RAX, ra);
                        rax_holder = -1;
                    }
                    /* fall through to alu_mem / isel */
                }
                if (j < ninst_f && alu_mem_side[j] != 0) {
                    int width = inst->width > 0 ? inst->width : 8;
                    int moff = alu_mem_off[j];
                    int mem_is_a = (alu_mem_side[j] == 2);
                    IRValue other = mem_is_a ? inst->b : inst->a;
                    int acc = pick_alu_acc(dr, -1);
                    uint8_t rr_op = 0x01;
                    if (inst->op == IR_SUB) rr_op = 0x29;
                    else if (inst->op == IR_BAND) rr_op = 0x21;
                    else if (inst->op == IR_BOR) rr_op = 0x09;
                    else if (inst->op == IR_BXOR) rr_op = 0x31;
                    if (!remat_sole_frame_load(&out->text, fn, ssa_def,
                                               alloca_off, other, acc))
                        ensure_reg(&out->text, other, acc, ra);
                    emit_arith_rm_disp(&out->text, rr_op, acc, REG_RBP, moff,
                                      width);
                    finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                                  inst->is_unsigned);
                } else if (j < ninst_f && alu_ld_at[j] >= 0) {
                    size_t ldi = (size_t)alu_ld_at[j];
                    const IRInst *ld = &fn->insts.data[ldi];
                    int width = ld->width > 0 ? ld->width
                                              : (inst->width > 0 ? inst->width : 8);
                    uint8_t rr_op = 0x01;
                    if (inst->op == IR_SUB) rr_op = 0x29;
                    else if (inst->op == IR_BAND) rr_op = 0x21;
                    else if (inst->op == IR_BOR) rr_op = 0x09;
                    else if (inst->op == IR_BXOR) rr_op = 0x31;
                    IRValue other = -1;
                    if (inst->a == ld->dst) other = inst->b;
                    else if (inst->b == ld->dst) other = inst->a;
                    else {
                        for (int side = 0; side < 2; side++) {
                            IRValue cand = side ? inst->b : inst->a;
                            if (cand < 0 || cand >= fn->next_value_id
                                || ssa_def[cand] < 0)
                                continue;
                            const IRInst *br = &fn->insts.data[ssa_def[cand]];
                            if ((br->op == IR_COPY || br->op == IR_TRUNC)
                                && br->a == ld->dst) {
                                other = side ? inst->a : inst->b;
                                break;
                            }
                        }
                        if (other < 0) other = inst->a;
                    }
                    int ptr_off = 0;
                    int lfolded = fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &ptr_off, 0);
                    IRValue af_base = -1, af_idx = -1;
                    int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                    if (!lfolded) {
                        int af_sole = ld->a < 0 || raw_uses[ld->a] <= 1;
                        int af_adj = ld->a >= 0 && ld->a < fn->next_value_id
                                     && ssa_def[ld->a] >= 0
                                     && cg_real_delta(fn, ssa_def[ld->a], ldi) == 0
                                     && af_sole;
                        if (local_abs_af(ir, fn, ssa_def, alloca_off, ld->a,
                                         &af_base, &af_idx, &af_sc, &af_disp)) {
                            af_kind = AF_SIB;
                        } else {
                            int k = classify_ptr_addr(fn, ssa_def, alloca_off, ld->a,
                                                      &af_base, &af_idx, &af_sc, &af_disp);
                            if (k == AF_RBP_IDX
                                || (k != AF_NONE
                                    && (af_adj || af_disp_only_ok(fn, ssa_def, ld->a, af_base, af_idx))))
                                af_kind = k;
                        }
                        if (af_kind != AF_NONE && af_idx >= 0) {
                            IRValue inner = af_idx;
                            int psc = 0;
                            if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                                af_idx = inner;
                                af_sc = psc;
                            }
                        }
                    }
                    if (lfolded) {
                        int acc = pick_alu_acc(dr, -1);
                        ensure_reg(&out->text, other, acc, ra);
                        emit_arith_rm_disp(&out->text, rr_op, acc, REG_RBP,
                                           ptr_off, width);
                        finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                                      inst->is_unsigned);
                    } else if (af_kind == AF_RBP_IDX) {
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        int acc = pick_alu_acc(dr, idx_r);
                        if (acc == idx_r) acc = (idx_r == REG_RAX) ? REG_RDX : REG_RAX;
                        ensure_reg(&out->text, other, acc, ra);
                        if (af_idx >= 0)
                            emit_arith_rm_sib(&out->text, rr_op, acc, REG_RBP,
                                              idx_r, af_sc, af_disp, width);
                        else
                            emit_arith_rm_disp(&out->text, rr_op, acc, REG_RBP,
                                               af_disp, width);
                        finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                                      inst->is_unsigned);
                    } else if (af_kind == AF_SIB) {
                        const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                        int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                   ? emit_module_find_symbol(out, gn) : -1;
                        int abs_ok = gsym >= 0
                                     && out->syms[gsym].shndx != SECT_UNDEF;
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        if (abs_ok) {
                            int acc = pick_alu_acc(dr, idx_r);
                            if (acc == idx_r) acc = (idx_r == REG_RAX) ? REG_RDX : REG_RAX;
                            ensure_reg(&out->text, other, acc, ra);
                            size_t patch = emit_arith_rm_abs32(
                                &out->text, rr_op, acc, idx_r, af_sc, width);
                            emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                  gsym, af_disp);
                            finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                                          inst->is_unsigned);
                        } else {
                            int base_r = af_sib_base_reg(&out->text, af_base, idx_r, ra);
                            int acc = pick_alu_acc(dr, base_r);
                            if (acc == base_r || acc == idx_r) {
                                acc = REG_RAX;
                                if (acc == base_r || acc == idx_r) acc = REG_RDX;
                                if (acc == base_r || acc == idx_r) acc = REG_RCX;
                            }
                            ensure_reg(&out->text, other, acc, ra);
                            if (af_idx >= 0)
                                emit_arith_rm_sib(&out->text, rr_op, acc, base_r,
                                                  idx_r, af_sc, af_disp, width);
                            else
                                emit_arith_rm_disp(&out->text, rr_op, acc, base_r,
                                                   af_disp, width);
                            finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                                          inst->is_unsigned);
                        }
                    } else {
                        const char *rip_gn = peel_gaddr_name_unique(
                            fn, ssa_def, ld->a);
                        int rip_sym = -1;
                        if (rip_gn && gaddr_is_local_abs(ir, rip_gn)) {
                            rip_sym = emit_module_find_symbol(out, rip_gn);
                            if (rip_sym < 0
                                || out->syms[rip_sym].shndx == SECT_UNDEF)
                                rip_sym = -1;
                        }
                        if (rip_sym >= 0) {
                            int acc = pick_alu_acc(dr, -1);
                            ensure_reg(&out->text, other, acc, ra);
                            size_t patch = emit_arith_rm_rip(
                                &out->text, rr_op, acc, width);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                  rip_sym, -4);
                            finish_gp_dst(&out->text, acc, dr, inst->dst, ra,
                                          width, inst->is_unsigned);
                        } else {
                            int ptr_r = ensure_ptr(&out->text, ld->a, ra, 1);
                            int acc = pick_alu_acc(dr, ptr_r);
                            if (acc == ptr_r)
                                acc = (ptr_r == REG_RAX) ? REG_RDX : REG_RAX;
                            ensure_reg(&out->text, other, acc, ra);
                            emit_arith_rm_via_ptr(&out->text, rr_op, acc, ptr_r,
                                                  width);
                            finish_gp_dst(&out->text, acc, dr, inst->dst, ra,
                                          width, inst->is_unsigned);
                        }
                    }
                } else
                isel_arith(&out->text, inst, fn, ssa_def, ra, alloca_off, dr, 0,
                           (inst->op == IR_ADD || inst->op == IR_SUB)
                           && carry_hi_at[j] >= 0);
                if ((inst->op == IR_ADD || inst->op == IR_SUB)
                    && carry_hi_at[j] >= 0) {
                    /* CF still belongs to the low add/sub: finish_gp_dst
                     * only moves the sum, and ensure_reg only moves. */
                    const IRInst *hi = &fn->insts.data[carry_hi_at[j]];
                    int hdr = gp_home(ra, hi->dst);
                    if (carry_zero_hi[j]) {
                        const IRInst *zx = &fn->insts.data[(size_t)carry_hi_at[j] - 1];
                        IRValue hsrc = (hi->a == zx->dst) ? hi->b : hi->a;
                        int acc = pick_alu_acc(hdr, -1);
                        ensure_reg(&out->text, hsrc, acc, ra);
                        emit_arith_imm_w(&out->text, carry_is_sub[j] ? 3 : 2,
                                         acc, 0, 8);
                        finish_gp_dst(&out->text, acc, hdr, hi->dst, ra, 8, 1);
                    } else {
                        const IRInst *mid = &fn->insts.data[(size_t)carry_hi_at[j] - 1];
                        int bhome = gp_home(ra, mid->b);
                        int acc = pick_alu_acc(hdr, bhome);
                        ensure_reg(&out->text, mid->a, acc, ra);
                        int br = bhome >= 0 ? bhome : REG_RCX;
                        if (bhome < 0) ensure_reg(&out->text, mid->b, br, ra);
                        emit_arith_rr_w(&out->text, carry_is_sub[j] ? 0x19 : 0x11,
                                        acc, br, 8);
                        finish_gp_dst(&out->text, acc, hdr, hi->dst, ra, 8, 1);
                    }
                }
                break;

            case IR_MUL:
                if (mul_hi_at[j] >= 0) {
                    const IRInst *hi = &fn->insts.data[mul_hi_at[j]];
                    int lo_dr = gp_home(ra, inst->dst);
                    int hi_dr = gp_home(ra, hi->dst);
                    ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    ensure_reg(&out->text, inst->b, REG_RCX, ra);
                    emit_rex_if(&out->text, 1, 0, 0, REG_RCX);
                    emit_byte(&out->text, 0xF7);
                    emit_modrm(&out->text, 3, 4, REG_RCX);
                    if (lo_dr >= 0 && lo_dr != REG_RAX)
                        emit_mov_rr(&out->text, lo_dr, REG_RAX);
                    spill_if_needed(&out->text, inst->dst,
                                    lo_dr >= 0 ? lo_dr : REG_RAX, ra);
                    if (hi_dr >= 0 && hi_dr != REG_RDX)
                        emit_mov_rr(&out->text, hi_dr, REG_RDX);
                    spill_if_needed(&out->text, hi->dst,
                                    hi_dr >= 0 ? hi_dr : REG_RDX, ra);
                } else {
                    isel_arith(&out->text, inst, fn, ssa_def, ra, alloca_off, dr, 1, 0);
                }
                break;

            case IR_UMULH:
                /* MUL r/m64 writes the full unsigned product to RDX:RAX.
                 * RAX/RCX/RDX are selector scratches, not allocatable homes. */
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                ensure_reg(&out->text, inst->b, REG_RCX, ra);
                emit_rex_if(&out->text, 1, 0, 0, REG_RCX);
                emit_byte(&out->text, 0xF7);
                emit_modrm(&out->text, 3, 4, REG_RCX);
                if (dr >= 0 && dr != REG_RDX)
                    emit_mov_rr(&out->text, dr, REG_RDX);
                spill_if_needed(&out->text, inst->dst,
                                dr >= 0 ? dr : REG_RDX, ra);
                break;

            case IR_DIV:
            case IR_MOD: {
                int width = inst->width > 0 ? inst->width : 8;
                int w64 = alu_w64(width);
                /* Signed divide/modulo by constant power of 2 (2^k):
                 * avoids a ~30-cycle idiv using shift + sign bias. */
                int64_t div_imm = 0;
                if (divmod_at[j] < 0 && !inst->is_unsigned
                    && (width == 4 || width == 8)
                    && ssa_const_imm(fn, ssa_def, inst->b, &div_imm)
                    && div_imm >= 2) {
                    uint64_t du = (uint64_t)div_imm;
                    if ((du & (du - 1)) == 0) {
                        int k = 0;
                        while ((du >> k) > 1) k++;
                        int max_k = (inst->op == IR_MOD) ? 30 : (w64 ? 62 : 30);
                        if (k >= 1 && k <= max_k) {
                            int wbits = w64 ? 64 : 32;
                            ensure_reg(&out->text, inst->a, REG_RAX, ra);
                            emit_mov_rr(&out->text, REG_RDX, REG_RAX);
                            emit_shift_imm_w(&out->text, 7, REG_RDX, wbits - 1, width); /* sar $(W-1) */
                            emit_shift_imm_w(&out->text, 5, REG_RDX, wbits - k, width); /* shr $(W-k) */
                            emit_arith_rr_w(&out->text, 0x01, REG_RAX, REG_RDX, width); /* add rdx, rax */
                            if (inst->op == IR_DIV) {
                                emit_shift_imm_w(&out->text, 7, REG_RAX, k, width); /* sar $k, rax */
                            } else {
                                emit_arith_imm_w(&out->text, 4, REG_RAX, (int32_t)(du - 1), width); /* and $(2^k-1) */
                                emit_arith_rr_w(&out->text, 0x29, REG_RAX, REG_RDX, width); /* sub rdx, rax */
                            }
                            if (dr >= 0 && dr != REG_RAX)
                                emit_mov_rr(&out->text, dr, REG_RAX);
                            spill_if_needed(&out->text, inst->dst,
                                            dr >= 0 ? dr : REG_RAX, ra);
                            break;
                        }
                    }
                }
                /* 32-bit constant non-power-of-2 DIV/MOD/divmod via
                 * Granlund-Montgomery magic multiply (replaces ~25-cycle idiv). */
                int used_magic = 0;
                if (width == 4 && ssa_const_imm(fn, ssa_def, inst->b, &div_imm)
                    && div_imm >= 3 && div_imm <= 0x7fffffffLL
                    && (((uint64_t)div_imm & ((uint64_t)div_imm - 1)) != 0)) {
                    if (!inst->is_unsigned) {
                        uint32_t mag = 0;
                        int sh = 0;
                        if (compute_sdiv32_magic((int32_t)div_imm, &mag, &sh)) {
                            ensure_reg(&out->text, inst->a, REG_RCX, ra);
                            emit_movsxd_rr(&out->text, REG_RAX, REG_RCX);
                            emit_mov_imm32(&out->text, REG_RDX, (int32_t)mag);
                            emit_imul_rr_w(&out->text, REG_RAX, REG_RDX, 8);
                            emit_shift_imm_w(&out->text, 7, REG_RAX, 32 + sh, 8);
                            emit_mov_rr(&out->text, REG_RDX, REG_RCX);
                            emit_shift_imm_w(&out->text, 7, REG_RDX, 31, 4);
                            emit_arith_rr_w(&out->text, 0x29, REG_RAX, REG_RDX, 4);
                            if (divmod_at[j] >= 0 || inst->op == IR_MOD) {
                                emit_mov_rr(&out->text, REG_RDX, REG_RAX);
                                emit_imul_imm_w(&out->text, REG_RDX, (int32_t)div_imm, 4);
                                emit_arith_rr_w(&out->text, 0x29, REG_RCX, REG_RDX, 4);
                                emit_mov_rr(&out->text, REG_RDX, REG_RCX);
                            }
                            used_magic = 1;
                        }
                    } else {
                        uint32_t umag = 0;
                        int us = 0, uadd = 0;
                        if (compute_udiv32_magic((uint32_t)div_imm, &umag, &us, &uadd)) {
                            /* Use the dividend's GP home directly.  RCX is not
                             * allocatable; bouncing every dividend through it
                             * forced `mov %r8,%rcx; mov %ecx,%eax` (opt_fre).
                             * Keep src live and only copy into eax/edx like gcc. */
                            int src = gp_home(ra, inst->a);
                            if (src < 0 || src == REG_RAX || src == REG_RDX) {
                                ensure_reg(&out->text, inst->a, REG_RCX, ra);
                                src = REG_RCX;
                            }
                            if (uadd) {
                                /* gcc /7: mov src,edx; imulq $mag,%rdx; shr $32;
                                 * mov src,eax; sub edx,eax; shr; add; shr. */
                                emit_movl_rr(&out->text, REG_RDX, src);
                                emit_imul_imm_w(&out->text, REG_RDX,
                                                (int32_t)umag, 8);
                                emit_shift_imm_w(&out->text, 5, REG_RDX, 32, 8);
                                emit_movl_rr(&out->text, REG_RAX, src);
                                emit_arith_rr_w(&out->text, 0x29, REG_RAX,
                                                REG_RDX, 4);
                                emit_shift_imm_w(&out->text, 5, REG_RAX, 1, 4);
                                emit_arith_rr_w(&out->text, 0x01, REG_RAX,
                                                REG_RDX, 4);
                                if (us > 1)
                                    emit_shift_imm_w(&out->text, 5, REG_RAX,
                                                     us - 1, 4);
                            } else {
                                emit_movl_rr(&out->text, REG_RAX, src);
                                emit_mov_imm32(&out->text, REG_RDX,
                                               (int32_t)umag);
                                emit_imul_rr_w(&out->text, REG_RAX, REG_RDX, 8);
                                emit_shift_imm_w(&out->text, 5, REG_RAX,
                                                 32 + us, 8);
                            }
                            if (divmod_at[j] >= 0 || inst->op == IR_MOD) {
                                /* rem = src - quot*div into RDX; do not
                                 * clobber the dividend's live home. */
                                emit_mov_rr(&out->text, REG_RDX, REG_RAX);
                                emit_imul_imm_w(&out->text, REG_RDX,
                                                (int32_t)div_imm, 4);
                                emit_mov_rr(&out->text, REG_RCX, src);
                                emit_arith_rr_w(&out->text, 0x29, REG_RCX,
                                                REG_RDX, 4);
                                emit_mov_rr(&out->text, REG_RDX, REG_RCX);
                            }
                            used_magic = 1;
                        }
                    }
                }
                if (!used_magic) {
                    ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    ensure_reg(&out->text, inst->b, REG_RCX, ra);
                    if (inst->is_unsigned) {
                        emit_xor_rr(&out->text, REG_RDX);
                        emit_rex_if(&out->text, w64, 0, 0, REG_RCX);
                        emit_byte(&out->text, 0xF7);
                        emit_modrm(&out->text, 3, 6, REG_RCX);
                    } else if (w64) {
                        emit_cqto(&out->text);
                        emit_idiv_rcx(&out->text);
                    } else {
                        emit_byte(&out->text, 0x99); /* cdq */
                        emit_rex_if(&out->text, 0, 0, 0, REG_RCX);
                        emit_byte(&out->text, 0xF7);
                        emit_modrm(&out->text, 3, 7, REG_RCX);
                    }
                }
                if (divmod_at[j] >= 0) {
                    const IRInst *p2 = &fn->insts.data[divmod_at[j]];
                    IRValue q_v = (inst->op == IR_DIV) ? inst->dst : p2->dst;
                    IRValue r_v = (inst->op == IR_DIV) ? p2->dst : inst->dst;
                    int q_dr = gp_home(ra, q_v);
                    int r_dr = gp_home(ra, r_v);
                    mask_after_alu(&out->text, REG_RAX, width, inst->is_unsigned);
                    mask_after_alu(&out->text, REG_RDX, width, inst->is_unsigned);
                    if (q_dr >= 0 && q_dr != REG_RAX)
                        emit_mov_rr(&out->text, q_dr, REG_RAX);
                    spill_if_needed(&out->text, q_v,
                                    q_dr >= 0 ? q_dr : REG_RAX, ra);
                    if (r_dr >= 0 && r_dr != REG_RDX)
                        emit_mov_rr(&out->text, r_dr, REG_RDX);
                    spill_if_needed(&out->text, r_v,
                                    r_dr >= 0 ? r_dr : REG_RDX, ra);
                } else if (inst->op == IR_DIV) {
                    mask_after_alu(&out->text, REG_RAX, width, inst->is_unsigned);
                    if (inst->dst >= 0 && inst->dst < nvals_f
                        && div_lea_rax[inst->dst]) {
                        /* Leave quotient in %rax for the following scale-2 lea. */
                        ;
                    } else {
                        if (dr >= 0 && dr != REG_RAX)
                            emit_mov_rr(&out->text, dr, REG_RAX);
                        spill_if_needed(&out->text, inst->dst,
                                        dr >= 0 ? dr : REG_RAX, ra);
                    }
                } else {
                    mask_after_alu(&out->text, REG_RDX, width, inst->is_unsigned);
                    if (dr >= 0 && dr != REG_RDX)
                        emit_mov_rr(&out->text, dr, REG_RDX);
                    spill_if_needed(&out->text, inst->dst,
                                    dr >= 0 ? dr : REG_RDX, ra);
                }
                break;
            }

            case IR_NEG: {
                int width = inst->width > 0 ? inst->width : 8;
                /* Never negate in the source's home: coalesced in-place neg
                 * destroys later uses of src (abs SELECT+NEG+a). */
                int sh = gp_home(ra, inst->a);
                int acc = pick_alu_acc(dr, sh);
                ensure_reg(&out->text, inst->a, acc, ra);
                emit_unary_f7_w(&out->text, 3, acc, width);
                finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                              inst->is_unsigned);
                break;
            }

            case IR_BNOT: {
                int width = inst->width > 0 ? inst->width : 8;
                int acc = pick_alu_acc(dr, -1);
                ensure_reg(&out->text, inst->a, acc, ra);
                emit_unary_f7_w(&out->text, 2, acc, width);
                finish_gp_dst(&out->text, acc, dr, inst->dst, ra, width,
                              inst->is_unsigned);
                break;
            }

            case IR_SHL:
                isel_shift(&out->text, inst, fn, ssa_def, ra, alloca_off, dr, 4);
                break;
            case IR_SHR:
                isel_shift(&out->text, inst, fn, ssa_def, ra, alloca_off, dr,
                           inst->is_unsigned ? 5 : 7);
                break;
            case IR_ROL:
                isel_shift(&out->text, inst, fn, ssa_def, ra, alloca_off, dr, 0);
                break;

            case IR_EQ:
            case IR_NE:
            case IR_LT:
            case IR_LE:
            case IR_GT:
            case IR_GE: {
                int width = inst->width > 0 ? inst->width : 8;
                uint8_t cc = ir_cmp_to_setcc(inst->op, inst->is_unsigned);
                int cc_dst = (dr >= 0 && dr != REG_RAX && dr != REG_RCX)
                             ? dr : REG_RDX;
                /* Sole-use ZF ALU feeding EQ/NE 0: xor; alu; setcc.
                 * ret_only compares (is_prime): setcc into %al + movzbl so
                 * the return value is already in RAX (no rsi→rax shuttle). */
                if ((inst->op == IR_EQ || inst->op == IR_NE)
                    && alu_setcc_at[j] >= 0) {
                    const IRInst *alu = &fn->insts.data[alu_setcc_at[j]];
                    int aw = alu->width > 0 ? alu->width : 8;
                    int64_t aimm = 0;
                    int afb = alu->op != IR_NEG
                              && ssa_const_imm(fn, ssa_def, alu->b, &aimm)
                              && (imm_fits_i32(aimm)
                                  || ((alu->op == IR_BAND || alu->op == IR_BOR
                                       || alu->op == IR_BXOR)
                                      && imm_fits_bitwise_u32(aimm)));
                    int to_rax = leave_in_rax;
                    int zd = to_rax ? REG_RAX : cc_dst;
                    if (alu->op == IR_NEG) {
                        ensure_reg(&out->text, alu->a, REG_RAX, ra);
                        if (!to_rax) emit_xor_rr(&out->text, zd);
                        emit_unary_f7_w(&out->text, 3, REG_RAX, aw);
                    } else if (afb) {
                        int ext = 0;
                        if (alu->op == IR_SUB) ext = 5;
                        else if (alu->op == IR_BAND) ext = 4;
                        else if (alu->op == IR_BOR) ext = 1;
                        else if (alu->op == IR_BXOR) ext = 6;
                        ensure_reg(&out->text, alu->a, REG_RAX, ra);
                        if (!to_rax) emit_xor_rr(&out->text, zd);
                        int ew = aw;
                        int32_t enc = (int32_t)aimm;
                        if ((alu->op == IR_BAND || alu->op == IR_BOR
                             || alu->op == IR_BXOR)
                            && !imm_fits_i32(aimm)
                            && imm_fits_bitwise_u32(aimm)) {
                            ew = 4;
                            enc = (int32_t)(uint32_t)aimm;
                        }
                        emit_arith_imm_w(&out->text, ext, REG_RAX, enc, ew);
                    } else {
                        uint8_t rr = 0x01;
                        if (alu->op == IR_SUB) rr = 0x29;
                        else if (alu->op == IR_BAND) rr = 0x21;
                        else if (alu->op == IR_BOR) rr = 0x09;
                        else if (alu->op == IR_BXOR) rr = 0x31;
                        ensure_reg(&out->text, alu->a, REG_RAX, ra);
                        ensure_reg(&out->text, alu->b, REG_RCX, ra);
                        if (!to_rax) emit_xor_rr(&out->text, zd);
                        emit_arith_rr_w(&out->text, rr, REG_RAX, REG_RCX, aw);
                    }
                    if (to_rax) {
                        emit_setcc_r(&out->text, cc, REG_RAX);
                        /* movzbl %al, %eax — zero-extend the boolean. */
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0xB6);
                        emit_modrm(&out->text, 3, REG_RAX & 7, REG_RAX & 7);
                    } else {
                        emit_setcc_r(&out->text, cc, zd);
                        if (dr >= 0) {
                            if (dr != zd) emit_mov_rr(&out->text, dr, zd);
                        } else {
                            spill_if_needed(&out->text, inst->dst, zd, ra);
                        }
                    }
                    break;
                }
                int64_t imm = 0;
                int fb = ssa_const_imm(fn, ssa_def, inst->b, &imm) && imm_fits_i32(imm);
                /* Compare in the operands' homes when they have one.
                 * Forcing both sides into RAX/RCX clobbers a live home
                 * (cfg_rpo's hoisted &blk->num_succs lived in RAX, then
                 *  `cmp ci, num` reused RAX for ci and the next inner-loop
                 *  load used the stale pointer). */
                int ah = gp_home(ra, inst->a);
                int bh = fb ? -1 : gp_home(ra, inst->b);
                int lhs = (ah >= 0 && ah != REG_RSP) ? ah
                          : pick_gp_scratch(ra, -1, -1, -1);
                int rhs = -1;
                if (!fb)
                    rhs = (bh >= 0 && bh != REG_RSP && bh != lhs) ? bh
                          : pick_gp_scratch(ra, lhs, -1, -1);
                if (dr >= 0 && dr != REG_RSP && dr != lhs && dr != rhs)
                    cc_dst = dr;
                else
                    cc_dst = pick_gp_scratch(ra, lhs, rhs, dr);
                if (ah != lhs)
                    ensure_reg(&out->text, inst->a, lhs, ra);
                if (!fb && bh != rhs)
                    ensure_reg(&out->text, inst->b, rhs, ra);
                emit_xor_rr(&out->text, cc_dst);
                if (fb && imm == 0)
                    emit_test_r_w(&out->text, lhs, width);
                else if (fb)
                    emit_cmp_imm_w(&out->text, lhs, (int32_t)imm, width);
                else
                    emit_cmp_rr_w(&out->text, lhs, rhs, width);
                emit_setcc_r(&out->text, cc, cc_dst);
                if (dr >= 0) {
                    if (dr != cc_dst) emit_mov_rr(&out->text, dr, cc_dst);
                } else {
                    spill_if_needed(&out->text, inst->dst, cc_dst, ra);
                }
                break;
            }

            case IR_ALLOCA:
                break;

            case IR_COPY: {
                if (value_is_ld(fn, inst->dst) || (inst->a >= 0 && value_is_ld(fn, inst->a))) {
                    int src = inst->a;
                    int idx = x87_find(&x87, src);
                    if (idx < 0) {
                        if (x87.depth >= X87_MAX_DEPTH)
                            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, src, ld_off);
                        x87_note_push(&x87, src);
                        idx = 0;
                    }
                    /* Rename src → dst on the stack (phi writeback / move). */
                    /* Preheader → loop-phi COPY: write dst home when the COPY
                     * is not a backedge keep and dst has multiple uses.  Pure
                     * backedge renames keep residency for ldouble; strtofp's
                     * entry COPY is not followed by BR and needs the home.
                     * Also: if src stays live past this COPY (diamond
                     * if (neg) fval=-fval), write src's home before rename —
                     * but skip that on a true loop backedge so ldouble stays
                     * near 1.00x. */
                    {
                        /* Phi writebacks are often several IR_COPY then BR.
                         * Treat that run as a backedge keep so we do not
                         * fld+fstpt every iteration of ldouble-style loops. */
                        size_t k = j + 1;
                        int backedge = 0;
                        int true_backedge = 0;
                        while (k < fn->insts.len) {
                            const IRInst *sk = &fn->insts.data[k];
                            if (sk->op == IR_DBG_VALUE) { k++; continue; }
                            if (skip_body && skip_body[k]) { k++; continue; }
                            if (fused_skip && fused_skip[k]) { k++; continue; }
                            if (sk->op == IR_COPY && value_is_ld(fn, sk->dst))
                                { k++; continue; }
                            /* Induction/compare that feed the loop CBR. */
                            if (sk->op == IR_FCMP || sk->op == IR_EQ
                                || sk->op == IR_NE || sk->op == IR_LT
                                || sk->op == IR_LE || sk->op == IR_GT
                                || sk->op == IR_GE || sk->op == IR_ADD
                                || sk->op == IR_SUB || sk->op == IR_CONST)
                                { k++; continue; }
                            if (sk->op == IR_BR || sk->op == IR_CBR) {
                                backedge = 1;
                                if (sk->op == IR_BR) {
                                    int lab = (int)sk->imm;
                                    if (lab >= 0 && lab < nlabels
                                        && label_off[lab] != (size_t)-1)
                                        true_backedge = 1;
                                } else {
                                    int t = (int)sk->imm, f = (int)sk->b;
                                    if ((t >= 0 && t < nlabels
                                         && label_off[t] != (size_t)-1)
                                        || (f >= 0 && f < nlabels
                                            && label_off[f] != (size_t)-1))
                                        true_backedge = 1;
                                }
                            }
                            break;
                        }
                        /* Live src past a forward COPY (not loop latch). */
                        if (!true_backedge)
                            x87_mirror_if_multiuse(&out->text, &x87, ld_off,
                                                   raw_uses, src);
                        x87_rename(&x87, src, inst->dst);
                        if (!backedge
                            && raw_uses && raw_uses[inst->dst] > 1
                            && x87_find(&x87, inst->dst) >= 0
                            && !ld_is_const(fn, ssa_def, inst->dst)) {
                            int dix = x87_find(&x87, inst->dst);
                            if (dix > 0) x87_fxch_state(&out->text, &x87, dix);
                            emit_x87_fld_sti(&out->text, 0);
                            x87_note_push(&x87, inst->dst);
                            emit_ld_store(&out->text, inst->dst, ld_off);
                            x87_note_pop(&x87);
                        }
                    }
                    if (!x87_can_keep_st0(fn, skip_body, fused_skip, raw_uses,
                                          j, inst->dst)
                        && x87_find(&x87, inst->dst) >= 0
                        && !(raw_uses && raw_uses[inst->dst] >= 1)) {
                        if (x87.depth > 0 && x87.v[0] == inst->dst)
                            x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                    }
                    break;
                }
                if (value_is_float_class(fn, inst->dst) || (inst->a >= 0 && value_is_float_class(fn, inst->a))) {
                    int dr_xmm = (ra_xmm && inst->dst >= 0 && inst->dst < ra_xmm->num_values)
                                 ? ra_xmm->reg[inst->dst] : -1;
                    int ar_xmm = (ra_xmm && inst->a >= 0 && inst->a < ra_xmm->num_values)
                                 ? ra_xmm->reg[inst->a] : -1;
                    if (dr_xmm >= 0 && ar_xmm >= 0 && dr_xmm == ar_xmm) {
                        break;
                    }
                    ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm, gp_spill_area);
                    if (dr_xmm >= 0 && dr_xmm != XMM_SCRATCH0) {
                        emit_xmm_copy(&out->text, dr_xmm, XMM_SCRATCH0,
                                      value_vec_bytes(fn, inst->dst));
                    }
                    spill_if_needed_xmm(&out->text, inst->dst, dr_xmm >= 0 ? dr_xmm : XMM_SCRATCH0, ra_xmm, gp_spill_area);
                    break;
                }
                if (ra && inst->a >= 0 && inst->a < ra->num_values &&
                    inst->dst >= 0 && inst->dst < ra->num_values &&
                    ra->reg[inst->dst] == ra->reg[inst->a] &&
                    ra->reg[inst->dst] >= 0) {
                    break;
                }
                /* Sole-use GADDR rematerialized into this COPY dest. */
                if (gaddr_lea_at_copy[j] && inst->a >= 0
                    && ssa_def[inst->a] >= 0) {
                    const IRInst *ga = &fn->insts.data[ssa_def[inst->a]];
                    if (ga->op == IR_GADDR && ga->call_name) {
                        int target = dr >= 0 ? dr : REG_RAX;
                        int gsym = emit_module_find_symbol(out, ga->call_name);
                        int defined_here = (gsym >= 0
                                            && out->syms[gsym].shndx != SECT_UNDEF);
                        if (defined_here) {
                            size_t patch = emit_lea_rip(&out->text, target);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                  gsym, -4);
                        } else {
                            if (gsym < 0)
                                gsym = emit_module_add_undefined(out,
                                                                 ga->call_name);
                            size_t patch = emit_load_rip(&out->text, target);
                            emit_module_add_reloc(out, patch, R_X86_64_GOTPCREL,
                                                  gsym, -4);
                        }
                        if (dr < 0)
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        break;
                    }
                }
                if (dr >= 0) {
                    /* ensure_reg can move register-to-register or load a
                     * spill directly into the destination home. */
                    ensure_reg(&out->text, inst->a, dr, ra);
                } else {
                    ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                }
                break;
            }

            case IR_SELECT: {
                if (fused_test_at[j] >= 0 && fused_test_ld[j] >= 0) {
                    if (fused_test_flags_only[j]) {
                        /* Flags still live from the prior fused test of the
                         * same BAND — only cmov (do not remat/test). */
                        uint8_t cc = fused_inv_at[j] ? 0x04 /* e */ : 0x05 /* ne */;
                        int w = (inst->width == 8) ? 8 : 4;
                        int ah = gp_home(ra, inst->a);
                        int bh = gp_home(ra, inst->b);
                        int dest = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                        if (dr >= 0 && dr == ah && dr != bh) {
                            int false_r = (bh >= 0 && bh != REG_RSP && bh != dest)
                                          ? bh : REG_RCX;
                            if (false_r == dest)
                                false_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                            if (bh != false_r)
                                ensure_reg(&out->text, inst->b, false_r, ra);
                            emit_cmov_rr_w(&out->text, (uint8_t)(cc ^ 1), dest,
                                           false_r, w);
                        } else {
                            int true_r = (ah >= 0 && ah != REG_RSP && ah != dest)
                                         ? ah : REG_RCX;
                            if (true_r == dest)
                                true_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                            if (ah != true_r)
                                ensure_reg(&out->text, inst->a, true_r, ra);
                            if (bh != dest)
                                ensure_reg(&out->text, inst->b, dest, ra);
                            emit_cmov_rr_w(&out->text, cc, dest, true_r, w);
                        }
                        if (dr < 0)
                            spill_if_needed(&out->text, inst->dst, dest, ra);
                        break;
                    }
                    const IRInst *band = &fn->insts.data[fused_test_at[j]];
                    size_t ldi = (size_t)fused_test_ld[j];
                    const IRInst *ld = &fn->insts.data[ldi];
                    IRValue mask_v = fused_test_mask[j];
                    if (mask_v < 0) mask_v = band->b;
                    int ptr_off = 0;
                    int lfolded = fold_ptr_off(fn, ssa_def, alloca_off, ld->a,
                                               &ptr_off, 0);
                    IRValue af_base = -1, af_idx = -1;
                    int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                    if (!lfolded) {
                        int af_sole = ld->a < 0 || raw_uses[ld->a] <= 1;
                        int af_adj = ld->a >= 0 && ld->a < fn->next_value_id
                                     && ssa_def[ld->a] >= 0
                                     && cg_real_delta(fn, ssa_def[ld->a], ldi) == 0
                                     && af_sole;
                        if (local_abs_af(ir, fn, ssa_def, alloca_off, ld->a,
                                         &af_base, &af_idx, &af_sc, &af_disp)) {
                            af_kind = AF_SIB;
                        } else {
                            int k = classify_ptr_addr(fn, ssa_def, alloca_off, ld->a,
                                                      &af_base, &af_idx, &af_sc, &af_disp);
                            if (k == AF_RBP_IDX
                                || (k != AF_NONE
                                    && (af_adj || af_disp_only_ok(fn, ssa_def, ld->a,
                                                                  af_base, af_idx))))
                                af_kind = k;
                        }
                        if (af_kind != AF_NONE && af_idx >= 0) {
                            IRValue inner = af_idx;
                            int psc = 0;
                            if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                                af_idx = inner;
                                af_sc = psc;
                            }
                        }
                    }
                    int ah0 = gp_home(ra, inst->a);
                    int bh0 = gp_home(ra, inst->b);
                    int dest0 = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                    int mr = REG_RDI;
                    {
                        int cands[4] = { REG_RDI, REG_RDX, REG_RAX, REG_RSI };
                        for (int ci = 0; ci < 4; ci++) {
                            int c = cands[ci];
                            if (c == REG_RCX || c == ah0 || c == bh0 || c == dest0)
                                continue;
                            mr = c;
                            break;
                        }
                    }
                    if (!remat_testmem_mask(&out->text, fn, ssa_def, ra,
                                            alloca_off, mask_v, mr)) {
                        int mh = gp_home(ra, mask_v);
                        if (mh >= 0 && mh != REG_RCX && mh != ah0 && mh != bh0
                            && mh != dest0)
                            mr = mh;
                        ensure_reg(&out->text, mask_v, mr, ra);
                    }
                    if (lfolded) {
                        emit_test_r8_disp(&out->text, REG_RBP, mr, ptr_off);
                    } else if (af_kind == AF_RBP_IDX) {
                        int idx_r = -1;
                        if (af_idx >= 0) {
                            idx_r = (mr == REG_RAX) ? REG_RDX : REG_RAX;
                            if (idx_r == mr) idx_r = REG_RCX;
                            if (!remat_testmem_index(&out->text, fn, ssa_def, ra,
                                                     alloca_off, af_idx, idx_r, 0))
                                ensure_reg(&out->text, af_idx, idx_r, ra);
                        }
                        if (af_idx >= 0)
                            emit_test_r8_sib(&out->text, REG_RBP, idx_r, af_sc, mr,
                                             af_disp);
                        else
                            emit_test_r8_disp(&out->text, REG_RBP, mr, af_disp);
                    } else if (af_kind == AF_SIB) {
                        const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                        int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                   ? emit_module_find_symbol(out, gn) : -1;
                        int abs_ok = gsym >= 0
                                     && out->syms[gsym].shndx != SECT_UNDEF;
                        int idx_r = -1;
                        if (af_idx >= 0) {
                            idx_r = (mr == REG_RAX) ? REG_RDX : REG_RAX;
                            if (idx_r == mr) idx_r = REG_RCX;
                            if (!remat_testmem_index(&out->text, fn, ssa_def, ra,
                                                     alloca_off, af_idx, idx_r, 0))
                                ensure_reg(&out->text, af_idx, idx_r, ra);
                        }
                        if (abs_ok) {
                            size_t patch = emit_test_r8_abs32(&out->text, mr, idx_r, af_sc);
                            emit_module_add_reloc(out, patch, R_X86_64_32S, gsym, af_disp);
                        } else {
                            int base_r = af_sib_base_reg(&out->text, af_base, idx_r, ra);
                            if (mr == base_r || (idx_r >= 0 && mr == idx_r)) {
                                int nm = REG_RAX;
                                if (nm == base_r || nm == idx_r) nm = REG_RDX;
                                if (nm == base_r || nm == idx_r) nm = REG_RCX;
                                if (nm != mr) {
                                    emit_mov_rr(&out->text, nm, mr);
                                    mr = nm;
                                }
                            }
                            if (af_idx >= 0)
                                emit_test_r8_sib(&out->text, base_r, idx_r, af_sc, mr,
                                                 af_disp);
                            else
                                emit_test_r8_disp(&out->text, base_r, mr, af_disp);
                        }
                    } else {
                        const char *rip_gn = peel_gaddr_name_unique(fn, ssa_def, ld->a);
                        int rip_sym = -1;
                        if (rip_gn && gaddr_is_local_abs(ir, rip_gn)) {
                            rip_sym = emit_module_find_symbol(out, rip_gn);
                            if (rip_sym < 0 || out->syms[rip_sym].shndx == SECT_UNDEF)
                                rip_sym = -1;
                        }
                        if (rip_sym >= 0) {
                            size_t patch = emit_test_r8_rip(&out->text, mr);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32, rip_sym, -4);
                        } else {
                            int ptr_r = ensure_ptr(&out->text, ld->a, ra, 1);
                            if (mr == ptr_r) {
                                int nm = (ptr_r == REG_RAX) ? REG_RDX : REG_RAX;
                                emit_mov_rr(&out->text, nm, mr);
                                mr = nm;
                            }
                            emit_test_r8_via_ptr(&out->text, ptr_r, mr);
                        }
                    }
                    /* Flags from test: inv=0 → cmovne (nonzero/true),
                     * inv=1 → cmove (zero). */
                    {
                        uint8_t cc = fused_inv_at[j] ? 0x04 /* e */ : 0x05 /* ne */;
                        int w = (inst->width == 8) ? 8 : 4;
                        int ah = gp_home(ra, inst->a);
                        int bh = gp_home(ra, inst->b);
                        int dest = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                        if (dr >= 0 && dr == ah && dr != bh) {
                            int false_r = (bh >= 0 && bh != REG_RSP && bh != dest)
                                          ? bh : REG_RCX;
                            if (false_r == dest)
                                false_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                            if (bh != false_r)
                                ensure_reg(&out->text, inst->b, false_r, ra);
                            emit_cmov_rr_w(&out->text, (uint8_t)(cc ^ 1), dest,
                                           false_r, w);
                        } else {
                            int true_r = (ah >= 0 && ah != REG_RSP && ah != dest)
                                         ? ah : REG_RCX;
                            if (true_r == dest)
                                true_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                            if (ah != true_r)
                                ensure_reg(&out->text, inst->a, true_r, ra);
                            if (bh != dest)
                                ensure_reg(&out->text, inst->b, dest, ra);
                            emit_cmov_rr_w(&out->text, cc, dest, true_r, w);
                        }
                        if (dr < 0)
                            spill_if_needed(&out->text, inst->dst, dest, ra);
                    }
                    break;
                }
                if (fused_cmp_at[j] >= 0) {
                    const IRInst *cmp = &fn->insts.data[fused_cmp_at[j]];
                    int cw = cmp->width > 0 ? cmp->width : 4;
                    int w = (inst->width == 8) ? 8 : 4;
                    uint8_t cc = (uint8_t)(ir_cmp_to_setcc(cmp->op, cmp->is_unsigned) & 0x0F);
                    /* Compare before any move: mov preserves flags, but it
                     * can overwrite the register that held the immediate. */
                    {
                        int64_t aimm = 0, bimm = 0;
                        int a_const = ssa_const_imm_chain(fn, ssa_def, cmp->a, &aimm)
                                      && imm_fits_i32(aimm);
                        int b_const = ssa_const_imm_chain(fn, ssa_def, cmp->b, &bimm)
                                      && imm_fits_i32(bimm);
                        if (b_const && !a_const) {
                            int lhs_h = gp_home(ra, cmp->a);
                            int cmp_r = (lhs_h >= 0 && lhs_h != REG_RSP) ? lhs_h : REG_RDX;
                            if (lhs_h != cmp_r)
                                ensure_reg(&out->text, cmp->a, cmp_r, ra);
                            emit_cmp_imm_w(&out->text, cmp_r, (int32_t)bimm, cw);
                        } else if (a_const && !b_const) {
                            int rhs_h = gp_home(ra, cmp->b);
                            int rr = (rhs_h >= 0 && rhs_h != REG_RSP) ? rhs_h : REG_RCX;
                            if (rhs_h != rr)
                                ensure_reg(&out->text, cmp->b, rr, ra);
                            emit_mov_imm32(&out->text, REG_RDX, (int32_t)aimm);
                            emit_cmp_rr_w(&out->text, REG_RDX, rr, cw);
                        } else {
                            int lhs_h = gp_home(ra, cmp->a);
                            int cmp_r = (lhs_h >= 0 && lhs_h != REG_RSP) ? lhs_h : REG_RDX;
                            if (lhs_h != cmp_r)
                                ensure_reg(&out->text, cmp->a, cmp_r, ra);
                            int rhs_h = gp_home(ra, cmp->b);
                            int rr = (rhs_h >= 0 && rhs_h != REG_RSP && rhs_h != cmp_r)
                                     ? rhs_h : REG_RCX;
                            if (rr == cmp_r) rr = (cmp_r == REG_RCX) ? REG_RDX : REG_RCX;
                            if (rhs_h != rr)
                                ensure_reg(&out->text, cmp->b, rr, ra);
                            emit_cmp_rr_w(&out->text, cmp_r, rr, cw);
                        }
                    }
                    int ah = gp_home(ra, inst->a);
                    int bh = gp_home(ra, inst->b);
                    int dest = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                    /* Prefer true-in-dest + inverted cmov (gcc ccp: lea true;
                     * cmovne false).  Fall back to false-in-dest + cmov when
                     * the result already shares the false home. */
                    if (dr >= 0 && dr == ah && dr != bh) {
                        int false_r = (bh >= 0 && bh != REG_RSP && bh != dest)
                                      ? bh : REG_RCX;
                        if (false_r == dest)
                            false_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                        if (bh != false_r)
                            ensure_reg(&out->text, inst->b, false_r, ra);
                        emit_cmov_rr_w(&out->text, (uint8_t)(cc ^ 1), dest,
                                       false_r, w);
                    } else {
                        int true_r = (ah >= 0 && ah != REG_RSP && ah != dest)
                                     ? ah : REG_RCX;
                        if (true_r == dest)
                            true_r = (dest == REG_RCX) ? REG_RDX : REG_RCX;
                        if (ah != true_r)
                            ensure_reg(&out->text, inst->a, true_r, ra);
                        if (bh != dest)
                            ensure_reg(&out->text, inst->b, dest, ra);
                        emit_cmov_rr_w(&out->text, cc, dest, true_r, w);
                    }
                    if (dr < 0)
                        spill_if_needed(&out->text, inst->dst, dest, ra);
                    break;
                }
                int w = (inst->width == 8) ? 8 : 4;
                int cw = (inst->c >= 0 && inst->c < fn->value_meta_cap
                          && fn->value_width && fn->value_width[inst->c] == 8)
                         ? 8 : 4;
                int ah = gp_home(ra, inst->a);
                int bh = gp_home(ra, inst->b);
                int ch = gp_home(ra, inst->c);
                if (dr >= 0 && dr != REG_RSP && dr == bh && dr != ah && dr != ch) {
                    int ar = (ah >= 0 && ah != REG_RSP) ? ah : REG_RAX;
                    if (ar != ah) ensure_reg(&out->text, inst->a, ar, ra);
                    int cr = (ch >= 0 && ch != REG_RSP) ? ch : REG_RCX;
                    if (cr != ch) ensure_reg(&out->text, inst->c, cr, ra);
                    emit_test_r_w(&out->text, cr, cw);
                    emit_cmov_rr_w(&out->text, 0x05 /* NE */, dr, ar, w);
                } else if (dr >= 0 && dr != REG_RSP && dr == ah && dr != bh && dr != ch) {
                    int br = (bh >= 0 && bh != REG_RSP) ? bh : REG_RAX;
                    if (br != bh) ensure_reg(&out->text, inst->b, br, ra);
                    int cr = (ch >= 0 && ch != REG_RSP) ? ch : REG_RCX;
                    if (cr != ch) ensure_reg(&out->text, inst->c, cr, ra);
                    emit_test_r_w(&out->text, cr, cw);
                    emit_cmov_rr_w(&out->text, 0x04 /* E */, dr, br, w);
                } else {
                    int ar = (ah >= 0 && ah != REG_RSP) ? ah : REG_RDX;
                    if (ar != ah) ensure_reg(&out->text, inst->a, ar, ra);
                    int cr = (ch >= 0 && ch != REG_RSP) ? ch : REG_RCX;
                    if (cr != ch) ensure_reg(&out->text, inst->c, cr, ra);
                    ensure_reg(&out->text, inst->b, REG_RAX, ra);
                    emit_test_r_w(&out->text, cr, cw);
                    emit_cmov_rr_w(&out->text, 0x05 /* NE */, REG_RAX, ar, w);
                    if (dr >= 0 && dr != REG_RAX)
                        emit_mov_rr(&out->text, dr, REG_RAX);
                    spill_if_needed(&out->text, inst->dst,
                                    dr >= 0 ? dr : REG_RAX, ra);
                }
                break;
            }

            case IR_BITCAST: {
                int w64 = (inst->width == 8) ? 1 : 0;
                if (value_is_float_class(fn, inst->dst)) {
                    int ah = gp_home(ra, inst->a);
                    int sr = (ah >= 0 && ah != REG_RSP) ? ah : REG_RAX;
                    if (sr != ah) ensure_reg(&out->text, inst->a, sr, ra);
                    int dx = (dr >= 0) ? dr : XMM_SCRATCH0;
                    emit_byte(&out->text, 0x66);
                    emit_rex_if(&out->text, w64, dx, 0, sr);
                    emit_byte(&out->text, 0x0F);
                    emit_byte(&out->text, 0x6E);
                    emit_modrm(&out->text, 3, dx, sr);
                    if (dr < 0)
                        spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                            ra_xmm, gp_spill_area);
                } else {
                    int ah = (ra_xmm && inst->a >= 0 && inst->a < ra_xmm->num_values)
                             ? ra_xmm->reg[inst->a] : -1;
                    int sx = (ah >= 0) ? ah : XMM_SCRATCH0;
                    if (sx != ah)
                        ensure_reg_xmm(&out->text, inst->a, sx, ra_xmm, gp_spill_area);
                    int dg = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                    emit_byte(&out->text, 0x66);
                    emit_rex_if(&out->text, w64, sx, 0, dg);
                    emit_byte(&out->text, 0x0F);
                    emit_byte(&out->text, 0x7E);
                    emit_modrm(&out->text, 3, sx, dg);
                    if (dr < 0)
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                }
                break;
            }

            case IR_SEXT:
            case IR_ZEXT: {
                /* imm = source width.  Narrow (1/2-byte) LOAD_PTR/LOAD already
                 * emit movsx/movzx into the 64-bit register.  4-byte loads use
                 * movl (zero-extends), so a following SEXT still needs movsxd.
                 * A sole-use frame LOAD_PTR+SEXT fuses to one memory movsxd
                 * (gcc -O0 cltq from stack is still two ops; we beat that). */
                int src_w = (int)inst->imm;
                int target = dr >= 0 ? dr : REG_RAX;
                int fold_off = 0, fold_w = 0;
                if (inst->op == IR_SEXT
                    && sext_folds_frame_load(fn, ssa_def, alloca_off, raw_uses,
                                             inst, &fold_off, &fold_w)) {
                    if (fold_w == 4)
                        emit_movsxd_disp(&out->text, target, REG_RBP, fold_off);
                    else
                        emit_load_disp(&out->text, target, REG_RBP, fold_off,
                                       fold_w, 0);
                    spill_if_needed(&out->text, inst->dst, target, ra);
                    break;
                }
                int already = mask_nop[j];
                if ((src_w == 1 || src_w == 2) && inst->a >= 0
                    && inst->a < fn->next_value_id && ssa_def[inst->a] >= 0) {
                    const IRInst *ld = &fn->insts.data[ssa_def[inst->a]];
                    if ((ld->op == IR_LOAD_PTR || ld->op == IR_LOAD)
                        && ld->width == src_w
                        && ((inst->op == IR_ZEXT && ld->is_unsigned)
                            || (inst->op == IR_SEXT && !ld->is_unsigned)))
                        already = 1;
                }
                /* SEXT of (x & mask) with mask clearing bit 31: result is
                 * already non-negative in the low 32 bits (bitfield / (int)(u&k)).
                 * Skip movsxd — gcc just keeps the and result. */
                if (!already && inst->op == IR_SEXT && src_w == 4
                    && inst->a >= 0 && inst->a < fn->next_value_id) {
                    IRValue cur = inst->a;
                    for (int depth = 0; depth < 6 && cur >= 0
                         && cur < fn->next_value_id && ssa_def[cur] >= 0;
                         depth++) {
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op == IR_COPY || d->op == IR_ZEXT
                            || d->op == IR_TRUNC) {
                            cur = d->a;
                            continue;
                        }
                        if (d->op != IR_BAND) break;
                        int64_t imm = 0;
                        int ok = 0;
                        /* Mask may be ZEXT/TRUNC of CONST (bitfield). */
                        if (ssa_extended_const(fn, ssa_def, d->b, &imm)) ok = 1;
                        else if (ssa_extended_const(fn, ssa_def, d->a, &imm))
                            ok = 1;
                        if (ok && imm >= 0
                            && (imm_fits_i32(imm) || imm_fits_bitwise_u32(imm))
                            && (imm & 0x80000000u) == 0)
                            already = 1;
                        break;
                    }
                }
                if (!already) {
                    int ahome = gp_home(ra, inst->a);
                    if (ahome >= 0) {
                        if (inst->op == IR_SEXT)
                            emit_movsx_rr(&out->text, target, ahome, src_w);
                        else
                            emit_movzx_rr(&out->text, target, ahome, src_w);
                    } else {
                        ensure_reg(&out->text, inst->a, target, ra);
                        if (inst->op == IR_SEXT)
                            emit_movsx_rr(&out->text, target, target, src_w);
                        else
                            emit_movzx_rr(&out->text, target, target, src_w);
                    }
                } else {
                    ensure_reg(&out->text, inst->a, target, ra);
                }
                spill_if_needed(&out->text, inst->dst, target, ra);
                break;
            }

            case IR_TRUNC: {
                /* Narrow `a` to inst->width and re-extend it to 64 bits, so
                 * the result upholds the invariant every other opcode relies
                 * on: a value of width W is correctly extended in its 64-bit
                 * register.  Skipping the mask (treating TRUNC as a pure
                 * register-level no-op) leaves the source's high bits behind,
                 * and the comparison opcodes issue a 64-bit `cmp` without
                 * re-masking — so `(unsigned)wide64 == 1` compared false
                 * whenever the discarded half was non-zero.
                 *
                 * Same-width signedness retag ((int)u / (unsigned)i): bits are
                 * unchanged.  Remasking with movsxd would only matter for a
                 * later 64-bit use; 32-bit ALU (gcc -O0 shape) does not care,
                 * and the movsxd shows up hot in init/switch benches. */
                if ((int)inst->imm == inst->width) {
                    if (ra && inst->a >= 0 && inst->a < ra->num_values &&
                        inst->dst >= 0 && inst->dst < ra->num_values &&
                        ra->reg[inst->dst] == ra->reg[inst->a] &&
                        ra->reg[inst->dst] >= 0)
                        break;
                    if (dr >= 0)
                        ensure_reg(&out->text, inst->a, dr, ra);
                    else {
                        ensure_reg(&out->text, inst->a, REG_RAX, ra);
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    }
                    break;
                }
                int trunc_u = inst->is_unsigned;
                int trunc_nop = mask_nop[j];
                if (!trunc_u && inst->width == 4 && inst->a >= 0
                    && inst->a < fn->next_value_id) {
                    IRValue cur = inst->a;
                    for (int depth = 0; depth < 6 && cur >= 0
                         && cur < fn->next_value_id && ssa_def[cur] >= 0;
                         depth++) {
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op == IR_COPY || d->op == IR_ZEXT) {
                            cur = d->a;
                            continue;
                        }
                        if (d->op != IR_BAND) break;
                        int64_t imm = 0;
                        int ok = 0;
                        if (ssa_extended_const(fn, ssa_def, d->b, &imm)) ok = 1;
                        else if (ssa_extended_const(fn, ssa_def, d->a, &imm))
                            ok = 1;
                        /* Non-negative mask: 32-bit and already zero-extends;
                         * skip the retag movl (logic bump args / gcc -O0). */
                        if (ok && imm >= 0
                            && (imm_fits_i32(imm) || imm_fits_bitwise_u32(imm))
                            && (imm & 0x80000000u) == 0) {
                            trunc_u = 1;
                            trunc_nop = 1;
                        }
                        break;
                    }
                }
                if (ra && inst->a >= 0 && inst->a < ra->num_values &&
                    inst->dst >= 0 && inst->dst < ra->num_values &&
                    ra->reg[inst->dst] == ra->reg[inst->a] &&
                    ra->reg[inst->dst] >= 0) {
                    if (!trunc_nop)
                        mask_to_width(&out->text, ra->reg[inst->dst],
                                      inst->width, trunc_u);
                    break;
                }
                if (dr >= 0) {
                    /* Sole-use narrow TRUNC before a width-1/2 store
                     * (mask_nop): keep the source register and let the
                     * store read its low byte when the store is adjacent.
                     * Non-adjacent stores must copy: the source home may
                     * be clobbered before the store (runtime printf). */
                    if (trunc_nop) {
                        int sh = gp_home(ra, inst->a);
                        int store_at = -1;
                        if (sh >= 0 && sh != REG_RSP && inst->dst >= 0) {
                            for (size_t uj = (size_t)j + 1; uj < fn->insts.len;
                                 uj++) {
                                if (skip_body[uj] || fused_skip[uj]) continue;
                                const IRInst *u = &fn->insts.data[uj];
                                if ((u->op == IR_STORE_PTR || u->op == IR_STORE)
                                    && u->b == inst->dst
                                    && (u->width == 1 || u->width == 2)
                                    && cg_real_delta(fn, j, uj) == 0)
                                    store_at = (int)uj;
                                break;
                            }
                        }
                        if (store_at >= 0) {
                            trunc_fwd_v = inst->dst;
                            trunc_fwd_reg = sh;
                            break;
                        }
                    }
                    ensure_reg(&out->text, inst->a, dr, ra);
                    if (!trunc_nop)
                        mask_to_width(&out->text, dr, inst->width, trunc_u);
                } else {
                    /* Materialize the source with ensure_reg, not old_load:
                     * old_load addresses `a` at the pre-regalloc slot
                     * -8*(a+1), which under register allocation is usually
                     * outside the frame entirely (the frame is sized for the
                     * spill slots, not one slot per SSA value). */
                    if (trunc_nop) {
                        int sh = gp_home(ra, inst->a);
                        int store_at = -1;
                        if (sh >= 0 && sh != REG_RSP && inst->dst >= 0) {
                            for (size_t uj = (size_t)j + 1; uj < fn->insts.len;
                                 uj++) {
                                if (skip_body[uj] || fused_skip[uj]) continue;
                                const IRInst *u = &fn->insts.data[uj];
                                if ((u->op == IR_STORE_PTR || u->op == IR_STORE)
                                    && u->b == inst->dst
                                    && (u->width == 1 || u->width == 2)
                                    && cg_real_delta(fn, j, uj) == 0)
                                    store_at = (int)uj;
                                break;
                            }
                        }
                        if (store_at >= 0) {
                            trunc_fwd_v = inst->dst;
                            trunc_fwd_reg = sh;
                            break;
                        }
                    }
                    ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    if (!trunc_nop)
                        mask_to_width(&out->text, REG_RAX, inst->width,
                                      trunc_u);
                    if (trunc_nop) {
                        trunc_fwd_v = inst->dst;
                        trunc_fwd_reg = REG_RAX;
                    } else {
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    }
                }
                break;
            }

            case IR_LOAD: {
                if (value_is_ld(fn, inst->dst) || (inst->a >= 0 && value_is_ld(fn, inst->a))) {
                    {
    int __ix = x87_find(&x87, inst->a);
    if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
    else if (__ix < 0) {
        if (x87.depth >= X87_MAX_DEPTH)
            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off);
        x87_note_push(&x87, inst->a);
    }
}
                    if (x87_can_keep_st0(fn, skip_body, fused_skip, raw_uses,
                                         j, inst->dst)) {
    if (x87.depth > 0) x87.v[0] = inst->dst;
    else x87_note_push(&x87, inst->dst);
} else {
    if (x87.depth > 0 && x87.v[0] != inst->dst)
        x87_note_push(&x87, inst->dst);
    /* Prefer residency when live; only force home if clearly dead. */
    if (!(raw_uses && raw_uses[inst->dst] > 0)) {
        if (x87.depth > 0 && x87.v[0] == inst->dst)
            x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
        else
            emit_ld_store(&out->text, inst->dst, ld_off);
    } else if (x87.depth > 0) {
        x87.v[0] = inst->dst;
    }
}
                    /* Multi-use loads must hit ld_off: later uses fldt home
                     * after the first consumer takes the register copy. */
                    x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses,
                                           inst->dst);
                    break;
                }
                /* Pinned alloca (address-taken / asm output): always reload
                 * from the frame slot — asm storeback and IR_STORE write
                 * memory, not a phantom SSA home for the alloca id. */
                if (inst->a >= 0 && inst->a < fn->next_value_id
                    && alloca_off[inst->a] != 0) {
                    int off = alloca_off[inst->a];
                    int w = inst->width > 0 ? inst->width : 8;
                    int target = dr >= 0 ? dr : REG_RAX;
                    emit_load_disp(&out->text, target, REG_RBP, off, w,
                                   inst->is_unsigned);
                    if (dr < 0)
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    break;
                }
                if (value_is_float_class(fn, inst->dst) || (inst->a >= 0 && value_is_float_class(fn, inst->a))) {
                    int dr_xmm = (ra_xmm && inst->dst >= 0 && inst->dst < ra_xmm->num_values)
                                 ? ra_xmm->reg[inst->dst] : -1;
                    ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm, gp_spill_area);
                    if (dr_xmm >= 0 && dr_xmm != XMM_SCRATCH0) {
                        emit_xmm_copy(&out->text, dr_xmm, XMM_SCRATCH0,
                                      value_vec_bytes(fn, inst->dst));
                    }
                    spill_if_needed_xmm(&out->text, inst->dst, dr_xmm >= 0 ? dr_xmm : XMM_SCRATCH0, ra_xmm, gp_spill_area);
                    break;
                }
                /* Rarely reached: mem2reg usually eliminates LOAD. */
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                if (dr >= 0) {
                    if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                } else {
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                }
                break;
            }

            case IR_STORE: {
                if ((inst->a >= 0 && value_is_ld(fn, inst->a)) || (inst->b >= 0 && value_is_ld(fn, inst->b))) {
                    {
    int __ix = x87_find(&x87, inst->b);
    if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
    else if (__ix < 0) {
        if (x87.depth >= X87_MAX_DEPTH)
            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->b, ld_off);
        x87_note_push(&x87, inst->b);
    }
}
                    /* Popping st0 for the store; any other use reloads ld_off. */
                    if (inst->b >= 0 && raw_uses && raw_uses[inst->b] > 1
                        && !ld_is_const(fn, ssa_def, inst->b)
                        && ld_off[inst->b] != 0) {
                        emit_x87_fld_sti(&out->text, 0);
                        x87_note_push(&x87, inst->b);
                        emit_ld_store(&out->text, inst->b, ld_off);
                        x87_note_pop(&x87);
                    }
                    emit_ld_store(&out->text, inst->a, ld_off);
                    x87_note_pop(&x87);
                    break;
                }
                if ((inst->a >= 0 && value_is_float_class(fn, inst->a)) || (inst->b >= 0 && value_is_float_class(fn, inst->b))) {
                    int ar_xmm = (ra_xmm && inst->a >= 0 && inst->a < ra_xmm->num_values)
                                 ? ra_xmm->reg[inst->a] : -1;
                    if (ar_xmm >= 0) {
                        ensure_reg_xmm(&out->text, inst->b, ar_xmm, ra_xmm, gp_spill_area);
                    } else {
                        ensure_reg_xmm(&out->text, inst->b, XMM_SCRATCH0, ra_xmm, gp_spill_area);
                        spill_if_needed_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm, gp_spill_area);
                    }
                    break;
                }
                if (inst->a >= 0 && inst->a < fn->next_value_id
                    && alloca_off[inst->a] != 0 && mem_rmw[j] >= 1
                    && mem_rmw[j] <= 7) {
                    emit_arith_imm_disp_w(&out->text, mem_rmw[j] - 1, REG_RBP,
                                          mem_rmw_imm[j], alloca_off[inst->a],
                                          inst->width);
                    break;
                }
                if (inst->a >= 0 && inst->a < fn->next_value_id
                    && alloca_off[inst->a] != 0 && mem_rmw[j] >= 10) {
                    IRValue ov = (IRValue)mem_rmw_imm[j];
                    ensure_reg(&out->text, ov, REG_RAX, ra);
                    emit_arith_r_disp_w(&out->text, mem_rmw[j] - 10, REG_RBP,
                                        REG_RAX, alloca_off[inst->a],
                                        inst->width);
                    break;
                }
                /* Pinned alloca: store into the frame slot. */
                if (inst->a >= 0 && inst->a < fn->next_value_id
                    && alloca_off[inst->a] != 0) {
                    int off = alloca_off[inst->a];
                    int w = inst->width > 0 ? inst->width : 8;
                    ensure_reg(&out->text, inst->b, REG_RAX, ra);
                    emit_store_disp(&out->text, REG_RBP, REG_RAX, off, w);
                    break;
                }
                /* [a] = b.  Rarely reached — mem2reg normally removes it. */
                int ar = (ra && inst->a >= 0 && inst->a < ra->num_values)
                         ? ra->reg[inst->a] : -1;
                if (ar >= 0) {
                    ensure_reg(&out->text, inst->b, ar, ra);
                } else {
                    ensure_reg(&out->text, inst->b, REG_RAX, ra);
                    spill_if_needed(&out->text, inst->a, REG_RAX, ra);
                }
                break;
            }

            case IR_ADDR: {
                /* dst = &alloca_slot.  Get alloca's byte-offset from rbp. */
                int off = 0;
                if (inst->a >= 0 && inst->a < fn->next_value_id)
                    off = alloca_off[inst->a];
                if (off == 0) {
                    /* Alloca wasn't laid out as pinned — this is a bug in IR-gen
                     * (should have set alloca_bytes>0). */
                    fprintf(stderr, "fakecc: IR_ADDR on non-pinned alloca %d\n", inst->a);
                    exit(1);
                }
                int target = dr >= 0 ? dr : REG_RAX;
                emit_lea_rbp(&out->text, target, off);
                /* Alignments > 16: incoming rbp is only 16-aligned, so bump. */
                if (inst->a >= 0 && inst->a < fn->next_value_id && ssa_def[inst->a] >= 0) {
                    const IRInst *al = &fn->insts.data[ssa_def[inst->a]];
                    int aln = (al->op == IR_ALLOCA) ? (int)al->imm : 0;
                    if (aln >= 32) {
                        emit_add_imm32(&out->text, target, aln - 1);
                        emit_and_imm32(&out->text, target, (int32_t)-aln);
                    }
                }
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_GADDR: {
                /* dst = &global; target name in inst->call_name.  If the
                 * global is defined in THIS module, its address is a link-time
                 * constant — emit `lea r, [rip+0]` + PC32 reloc as before.
                 * Otherwise (cross-module global or external libc variable) the
                 * address is only known via the GOT: emit `mov r, [rip+0]`
                 * (a qword load) + a GOTPCREL reloc.  The linker fills the GOT
                 * entry with the symbol's address, so `r` ends up holding
                 * `&global` in both cases.  This is what makes external data
                 * (e.g. `stderr`) loadable — a plain PC32 would resolve to the
                 * PLT stub, which is wrong for variables.
                 * remat==2: skip the def; ensure_reg remats lea at each use. */
                if (ra && inst->dst >= 0 && inst->dst < ra->num_values
                    && ra->remat && ra->remat[inst->dst] == 2)
                    break;
                int target = dr >= 0 ? dr : REG_RAX;
                int gsym = emit_module_find_symbol(out, inst->call_name);
                int defined_here = (gsym >= 0 && out->syms[gsym].shndx != SECT_UNDEF);
                if (defined_here) {
                    size_t patch = emit_lea_rip(&out->text, target);
                    emit_module_add_reloc(out, patch, R_X86_64_PC32, gsym, -4);
                } else {
                    if (gsym < 0)
                        gsym = emit_module_add_undefined(out, inst->call_name);
                    size_t patch = emit_load_rip(&out->text, target);
                    emit_module_add_reloc(out, patch, R_X86_64_GOTPCREL, gsym, -4);
                }
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_GADDR_TLS: {
                /* dst = &__thread-global; target name in inst->call_name.
                 *
                 * Emit the x86-64 Initial-Exec (IE) TLS address sequence so the
                 * same .o works in a static executable and in a DSO:
                 *
                 *   movq %fs:0, %rdst           # load thread pointer from %fs
                 *   addq x@gottpoff(%rip), %rdst # add TPOFF from a GOT slot
                 *
                 * The linker patches the RIP-relative disp with R_X86_64_GOTTPOFF.
                 * The GOT slot is filled with TPOFF (S - tls_end) at static link,
                 * or with a dynamic R_X86_64_TPOFF64 in a shared object.
                 * Local-Exec TPOFF32 is used for executables (g_tls_local_exec);
                 * shared objects keep IE because ld.so rejects dynamic TPOFF32.
                 *
                 * NOTE: `lea %fs:[rip+disp32]` is NOT equivalent — on x86-64 the
                 * `lea` instruction ignores segment overrides entirely, so the %fs
                 * prefix is a no-op.  The correct TP read is `movq %fs:0, %reg`. */
                int target = dr >= 0 ? dr : REG_RAX;
                int gsym = emit_module_find_symbol(out, inst->call_name);
                if (gsym < 0)
                    gsym = emit_module_add_undefined_type(out, inst->call_name,
                                                         6 /* STT_TLS */);
                else if (out->syms[gsym].shndx == SECT_UNDEF
                         && out->syms[gsym].type == 0)
                    out->syms[gsym].type = 6 /* STT_TLS */;
                if (target_current()->os == TOS_WINDOWS) {
                    /* Native Windows PE x86-64 TLS:
                     * 1. Load _tls_index (DWORD, zero-extended) into scratch.
                     *    Scratch is RAX or RDX (staging registers outside ALLOCATABLE_REGS).
                     * 2. Load ThreadLocalStoragePointer from gs:[0x58] into target.
                     * 3. Load TLS module block pointer from [target + scratch*8] into target.
                     * 4. Add per-symbol TLS offset (IMAGE_REL_AMD64_SECREL) to target.
                     */
                    int scratch = (target == REG_RAX) ? REG_RDX : REG_RAX;
                    int isym = emit_module_find_symbol(out, "_tls_index");
                    if (isym < 0)
                        isym = emit_module_add_undefined(out, "_tls_index");

                    /* mov scratch32, [_tls_index(%rip)] */
                    size_t patch_idx = emit_load_rip32(&out->text, scratch);
                    emit_module_add_reloc(out, patch_idx, R_X86_64_PC32, isym, -4);

                    /* mov target, gs:[0x58] */
                    emit_mov_gs58_reg(&out->text, target);

                    /* mov target, [target + scratch*8] */
                    emit_load_sib(&out->text, target, target, scratch, 3, 0, 8, 0);

                    /* add target, $offset (reloc: R_PE_SECREL against gsym) */
                    emit_rex_wrb(&out->text, 1, 0, target);
                    emit_byte(&out->text, 0x81);
                    emit_modrm(&out->text, 3, 0, target);
                    size_t patch_off = out->text.len;
                    emit_int32(&out->text, 0);
                    emit_module_add_reloc(out, patch_off, R_PE_SECREL, gsym, 0);
                } else if (g_tls_local_exec
                           && target_current()->objfmt == TARGET_OBJFMT_ELF
                           && (out->syms[gsym].shndx == SECT_TDATA
                               || out->syms[gsym].shndx == SECT_TBSS)) {
                    /* Local-Exec (executable): movq %fs:0, %r; add $tpoff, %r.
                     * Matches gcc -O0 -fno-pic; avoids a GOT load per access.
                     * Undefined/external TLS still uses IE below. */
                    emit_mov_fs0_reg(&out->text, target);
                    emit_rex_wrb(&out->text, 1, 0, target);
                    emit_byte(&out->text, 0x81);
                    emit_modrm(&out->text, 3, 0, target & 7);
                    size_t patch = out->text.len;
                    emit_int32(&out->text, 0);
                    emit_module_add_reloc(out, patch, R_X86_64_TPOFF32, gsym, 0);
                } else {
                    /* Initial-Exec: movq %fs:0, %r; addq x@gottpoff(%rip), %r */
                    emit_mov_fs0_reg(&out->text, target);
                    size_t patch = emit_add_rip(&out->text, target);
                    emit_module_add_reloc(out, patch, R_X86_64_GOTTPOFF, gsym, -4);
                }
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_LADDR: {
                /* dst = &&label — emit `lea r, [rip+0]` and record a label patch.
                 * imm = label_id.  The patch resolution (label_off[id] - after_off)
                 * gives the RIP-relative displacement to the label's code offset. */
                int target = dr >= 0 ? dr : REG_RAX;
                size_t patch = emit_lea_rip(&out->text, target);
                size_t after = out->text.len;
                ADD_PATCH(patch, inst->imm, after);
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_JMP_PTR: {
                x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                /* goto *ptr — emit `jmp *r11` (FF /4 with ModRM 0xE3).
                 * We load the pointer into R11 first. */
                ensure_reg(&out->text, inst->a, REG_R11, ra);
                /* REX.B for R11 */
                emit_byte(&out->text, 0x41);
                emit_byte(&out->text, 0xFF);
                emit_byte(&out->text, 0xE3);  /* ModRM: mod=11 reg=4(/4) rm=011 → 11100011 = 0xE3 */
                break;
            }

            case IR_BR_TABLE: {
                x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                /* Dense switch: bounds already checked.  Emit
                 *   lea rdx, table(%rip)
                 *   movsxd rax, [rdx+rax*4]
                 *   add rax, rdx
                 *   jmp *rax
                 * followed by rel32 offsets (label - table). */
                int n = inst->call_nargs;
                if (n <= 0 || !inst->call_args) {
                    size_t patch = emit_jmp_rel32(&out->text);
                    size_t after = out->text.len;
                    ADD_PATCH(patch, inst->imm, after);
                    break;
                }
                /* Index for [table+idx*4].  A 64-bit index that survived the
                 * unsigned range check is already < span, so its high bits
                 * are zero and it can be the SIB index directly.  A narrower
                 * index is zero-extended with one movl. */
                int idx_w = 4;
                if (fn->value_width && inst->a >= 0 && inst->a < fn->value_meta_cap
                    && fn->value_width[inst->a] > 0)
                    idx_w = fn->value_width[inst->a];
                int idx = gp_home(ra, inst->a);
                if (idx_w >= 8 && idx >= 0 && idx != REG_RDX && idx != REG_RSP) {
                    /* use idx as-is */
                } else if (idx >= 0 && idx != REG_RAX && idx_w <= 4) {
                    emit_movzx_rr(&out->text, REG_RAX, idx, 4);
                    idx = REG_RAX;
                } else {
                    ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    if (idx_w <= 4)
                        emit_movzx_rr(&out->text, REG_RAX, REG_RAX, 4);
                    idx = REG_RAX;
                }
                size_t lea_patch = emit_lea_rip(&out->text, REG_RDX);
                /* movsxd rax, dword ptr [rdx+idx*4] */
                emit_rex_if(&out->text, 1, REG_RAX, idx, REG_RDX);
                emit_byte(&out->text, 0x63); /* movsxd */
                emit_modrm_sib_disp(&out->text, REG_RAX, REG_RDX, idx, 2, 0);
                emit_add_rr(&out->text, REG_RAX, REG_RDX);
                /* jmp *rax */
                emit_byte(&out->text, 0xFF);
                emit_modrm(&out->text, 3, 4, REG_RAX);
                /* Align table to 4 bytes. */
                while (out->text.len & 3)
                    emit_byte(&out->text, 0x90);
                size_t table_off = out->text.len;
                patch_rel32(&out->text, lea_patch, table_off);
                for (int k = 0; k < n; k++) {
                    size_t e = out->text.len;
                    emit_int32(&out->text, 0);
                    ADD_PATCH(e, inst->call_args[k], table_off);
                }
                break;
            }

            case IR_FRAME_ADDR: {
                int target = dr >= 0 ? dr : REG_RAX;
                emit_mov_rr(&out->text, target, REG_RBP);
                int level = (int)inst->imm;
                for (int i = 0; i < level; i++) {
                    emit_load_base_off(&out->text, target, target, 0);
                }
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_RETURN_ADDR: {
                int target = dr >= 0 ? dr : REG_RAX;
                emit_mov_rr(&out->text, target, REG_RBP);
                int level = (int)inst->imm;
                for (int i = 0; i < level; i++) {
                    emit_load_base_off(&out->text, target, target, 0);
                }
                emit_load_base_off(&out->text, target, target, 8);
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_DYN_ALLOCA: {
                /* Dynamic stack allocation: size in inst->a.
                 * Load size into RAX, align to 16, sub from rsp, mov rsp to target. */
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                /* add $15, %rax: 48 83 C0 0F */
                emit_byte(&out->text, 0x48);
                emit_byte(&out->text, 0x83);
                emit_byte(&out->text, 0xC0);
                emit_byte(&out->text, 0x0F);
                /* and $-16, %rax: 48 83 E0 F0 */
                emit_byte(&out->text, 0x48);
                emit_byte(&out->text, 0x83);
                emit_byte(&out->text, 0xE0);
                emit_byte(&out->text, 0xF0);
                /* Windows commits stack a page at a time.  A dynalloca
                 * larger than the guard page must touch every page or the
                 * first write raises STATUS_STACK_OVERFLOW.  rax is the
                 * byte count; r11 and rcx are volatile here. */
                if (target_current()->os == TOS_WINDOWS) {
                    emit_byte(&out->text, 0x49); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xE3);                 /* mov r11, rsp */
                    emit_byte(&out->text, 0x49); emit_byte(&out->text, 0x29);
                    emit_byte(&out->text, 0xC3);                 /* sub r11, rax */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x3D);
                    emit_int32(&out->text, 4096);                /* cmp rax, 4096 */
                    emit_byte(&out->text, 0x72);                 /* jb skip */
                    size_t jb_at = out->text.len;
                    emit_byte(&out->text, 0);                    /* patched */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xE1);                 /* mov rcx, rsp */
                    size_t probe = out->text.len;
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x81);
                    emit_byte(&out->text, 0xE9);
                    emit_int32(&out->text, 0x1000);              /* sub rcx, 0x1000 */
                    emit_byte(&out->text, 0x80); emit_byte(&out->text, 0x39);
                    emit_byte(&out->text, 0x00);                 /* cmp byte [rcx], 0 */
                    emit_byte(&out->text, 0x4C); emit_byte(&out->text, 0x39);
                    emit_byte(&out->text, 0xD9);                 /* cmp rcx, r11 */
                    emit_byte(&out->text, 0x77);                 /* ja probe */
                    {
                        int rel = (int)probe - (int)(out->text.len + 1);
                        emit_byte(&out->text, (uint8_t)rel);
                    }
                    int skip = (int)out->text.len - (int)jb_at - 1;
                    out->text.data[jb_at] = (uint8_t)skip;
                }
                /* sub %rax, %rsp: 48 29 C4 */
                emit_byte(&out->text, 0x48);
                emit_byte(&out->text, 0x29);
                emit_byte(&out->text, 0xC4);
                /* result is %rsp */
                int target = dr >= 0 ? dr : REG_RAX;
                emit_mov_rr(&out->text, target, REG_RSP);
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_STACK_SAVE: {
                int target = dr >= 0 ? dr : REG_RAX;
                emit_mov_rr(&out->text, target, REG_RSP);
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_STACK_RESTORE: {
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                emit_mov_rr(&out->text, REG_RSP, REG_RAX);
                break;
            }

            case IR_LONGJMP: {
                ensure_reg(&out->text, inst->a, REG_RDI, ra);
                emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x8B); emit_byte(&out->text, 0x6F); emit_byte(&out->text, 0x00);
                emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x8B); emit_byte(&out->text, 0x67); emit_byte(&out->text, 0x10);
                emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x8B); emit_byte(&out->text, 0x47); emit_byte(&out->text, 0x08);
                emit_byte(&out->text, 0xFF); emit_byte(&out->text, 0xE0);
                break;
            }

            case IR_FADDR: {
                /* dst = &function; function name in inst->call_name.  Emit
                 * `lea r, [rip+0]` and record an FnAddrPatch resolved against
                 * the code symbol table (functions live in .code, not .data). */
                int target = dr >= 0 ? dr : REG_RAX;
                size_t patch = emit_lea_rip(&out->text, target);
                if (num_fnaddr_patches >= cap_fnaddr_patches) {
                    cap_fnaddr_patches = cap_fnaddr_patches ? cap_fnaddr_patches * 2 : 8;
                    fnaddr_patches = xrealloc(fnaddr_patches,
                                               cap_fnaddr_patches * sizeof(FnAddrPatch));
                }
                fnaddr_patches[num_fnaddr_patches].patch_off = patch;
                fnaddr_patches[num_fnaddr_patches].fn_name = xstrdup(inst->call_name);
                num_fnaddr_patches++;
                if (dr < 0)
                    spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                break;
            }

            case IR_LOAD_PTR: {
                /* dst = *ptr.  ptr = inst->a. */
                int ptr_off = 0;
                int folded = fold_ptr_off(fn, ssa_def, alloca_off, inst->a, &ptr_off, 0);
                IRValue af_base = -1, af_idx = -1;
                int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                int af_sole = inst->a < 0 || raw_uses[inst->a] <= 1;
                int af_adj = inst->a >= 0 && inst->a < fn->next_value_id
                             && ssa_def[inst->a] >= 0
                             && cg_real_delta(fn, ssa_def[inst->a], j) == 0
                             && af_sole;
                {
                    int fp_scalar = value_is_float_class(fn, inst->dst)
                                    && (inst->width == 4 || inst->width == 8);
                    int gp_scalar = !value_is_float_class(fn, inst->dst)
                                    && !value_is_ld(fn, inst->dst)
                                    && (inst->width == 1 || inst->width == 2
                                        || inst->width == 4 || inst->width == 8);
                    if (!folded && (gp_scalar || fp_scalar)) {
                        if (local_abs_af(ir, fn, ssa_def, alloca_off, inst->a,
                                         &af_base, &af_idx, &af_sc, &af_disp))
                            af_kind = AF_SIB;
                        else {
                            int k = classify_ptr_addr(fn, ssa_def, alloca_off,
                                                      inst->a, &af_base, &af_idx,
                                                      &af_sc, &af_disp);
                            if (k == AF_RBP_IDX
                                || (k != AF_NONE
                                    && (af_adj || af_disp_only_ok(fn, ssa_def, inst->a, af_base, af_idx))))
                                af_kind = k;
                        }
                    }
                }
                if (af_kind != AF_NONE && af_idx >= 0) {
                    IRValue inner = af_idx;
                    int psc = 0;
                    if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                        af_idx = inner;
                        af_sc = psc;
                    }
                }
                const char *rip_gn = NULL;
                int rip_sym = -1;
                int tls_sym = -1;
                if (!folded && af_kind == AF_NONE
                    && !value_is_float_class(fn, inst->dst) && !value_is_ld(fn, inst->dst)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8)) {
                    rip_gn = peel_gaddr_name_unique(fn, ssa_def, inst->a);
                    if (rip_gn && gaddr_is_local_abs(ir, rip_gn)) {
                        rip_sym = emit_module_find_symbol(out, rip_gn);
                        if (rip_sym < 0 || out->syms[rip_sym].shndx == SECT_UNDEF)
                            rip_sym = -1;
                    } else {
                        rip_gn = NULL;
                        const char *tgn = peel_gaddr_tls_name_unique(fn, ssa_def, inst->a);
                        if (tgn) tls_le_ok(out, tgn, &tls_sym);
                    }
                }
                int ptr_r = REG_RCX;
                if (!folded && af_kind == AF_NONE && rip_sym < 0 && tls_sym < 0)
                    ptr_r = ensure_ptr(&out->text, inst->a, ra,
                                       inst->width <= 8 && !value_is_ld(fn, inst->dst));
                if (value_is_ld(fn, inst->dst)) {
                    int push = (x87.depth == 1
                                && x87_push_on_other(fn, skip_body, fused_skip,
                                                    raw_uses, j, inst->dst,
                                                    x87.v[0]));
                    if (x87.depth > 0 && !push)
                        x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    if (folded)
                        emit_x87_fldt_disp(&out->text, REG_RBP, ptr_off);
                    else {
                        emit_byte(&out->text, 0xDB);
                        emit_modrm(&out->text, 0, 5, ptr_r & 7);
                    }
                    if (push) {
                        x87_note_push(&x87, inst->dst);
                    } else if (x87_can_keep_st0(fn, skip_body, fused_skip, raw_uses,
                                                j, inst->dst)) {
                        x87_note_push(&x87, inst->dst);
                    } else {
                        x87_note_push(&x87, inst->dst);
                        if (!(raw_uses && raw_uses[inst->dst] > 0))
                            x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                    }
                    x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses,
                                           inst->dst);
                } else if (value_is_float_class(fn, inst->dst)) {
                    int dst_xmm = dr >= 0 ? dr : XMM_SCRATCH0;
                    int vw = inst->width;
                    if (vw >= 64) {
                        if (folded)
                            {
                                int __fo = ptr_off;
                                int __fb = frame_reg_for(&__fo);
                                emit_evex_vmovups_mem(&out->text, dst_xmm, __fb, __fo, 0);
                            }
                        else
                            emit_evex_vmovups_via_ptr(&out->text, dst_xmm, ptr_r, 0);
                    } else if (vw >= 32) {
                        if (folded)
                            {
                                int __fo = ptr_off;
                                int __fb = frame_reg_for(&__fo);
                                emit_vmovups_mem(&out->text, dst_xmm, __fb, __fo, 0);
                            }
                        else
                            emit_vmovups_via_ptr(&out->text, dst_xmm, ptr_r, 0);
                    } else if (vw == 16) {
                        if (folded)
                            emit_movups_load_disp(&out->text, dst_xmm, REG_RBP, ptr_off);
                        else
                            emit_movups_load_via_ptr(&out->text, dst_xmm, ptr_r);
                    } else {
                        int is_float = (inst->width == 4);
                        if (folded)
                            emit_sse_load_disp(&out->text, dst_xmm, REG_RBP, ptr_off, is_float);
                        else if (af_kind == AF_RBP_IDX) {
                            int idx_r = af_idx >= 0
                                        ? ensure_index(&out->text, af_idx, ra) : -1;
                            if (af_idx >= 0)
                                emit_sse_load_sib(&out->text, dst_xmm, REG_RBP,
                                                  idx_r, af_sc, af_disp, is_float);
                            else
                                emit_sse_load_disp(&out->text, dst_xmm, REG_RBP,
                                                   af_disp, is_float);
                        } else if (af_kind == AF_SIB) {
                            const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                            int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                       ? emit_module_find_symbol(out, gn) : -1;
                            int abs_ok = gsym >= 0
                                         && out->syms[gsym].shndx != SECT_UNDEF;
                            IRValue live_v = -1;
                            int live_d = 0;
                            int live_di = -1;
                            if (af_live_ptr_disp(fn, ssa_def, ra, inst->a,
                                                 &live_v, &live_d))
                                live_di = (live_v >= 0) ? ssa_def[live_v] : -1;
                            /* needed[] false ⇒ defining lea was not emitted
                             * (all uses folded to abs32); gp_home is stale. */
                            if (live_di >= 0
                                && live_v >= 0 && live_v < fn->next_value_id
                                && needed && needed[live_v]
                                && !(fused_skip && fused_skip[live_di])
                                && !(skip_body && skip_body[live_di])) {
                                int live_r = gp_home(ra, live_v);
                                emit_sse_load_disp(&out->text, dst_xmm, live_r,
                                                   live_d, is_float);
                            } else {
                            int idx_r = af_idx >= 0
                                        ? ensure_index(&out->text, af_idx, ra) : -1;
                            if (abs_ok) {
                                size_t patch = emit_sse_load_abs32(
                                    &out->text, dst_xmm, idx_r, af_sc, is_float);
                                emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                      gsym, af_disp);
                            } else {
                                int base_r = af_sib_base_reg(&out->text, af_base,
                                                             idx_r, ra);
                                if (af_idx >= 0)
                                    emit_sse_load_sib(&out->text, dst_xmm, base_r,
                                                      idx_r, af_sc, af_disp, is_float);
                                else
                                    emit_sse_load_disp(&out->text, dst_xmm, base_r,
                                                       af_disp, is_float);
                            }
                            }
                        } else
                            emit_sse_load_via_ptr(&out->text, dst_xmm, ptr_r, is_float);
                    }
                    if (dr < 0)
                        spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                            ra_xmm, gp_spill_area);
                } else {
                    int dst_gp = dr >= 0 ? dr : REG_RAX;
                    if (folded)
                        emit_load_disp(&out->text, dst_gp, REG_RBP, ptr_off,
                                       inst->width, inst->is_unsigned);
                    else if (af_kind == AF_RBP_IDX) {
                        int idx_r = af_idx >= 0
                                    ? ensure_index(&out->text, af_idx, ra) : -1;
                        if (af_idx >= 0)
                            emit_load_sib(&out->text, dst_gp, REG_RBP, idx_r,
                                          af_sc, af_disp, inst->width, inst->is_unsigned);
                        else
                            emit_load_disp(&out->text, dst_gp, REG_RBP, af_disp,
                                           inst->width, inst->is_unsigned);
                    } else if (af_kind == AF_SIB) {
                        const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                        int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                   ? emit_module_find_symbol(out, gn) : -1;
                        int abs_ok = gsym >= 0
                                     && out->syms[gsym].shndx != SECT_UNDEF;
                        IRValue live_v = -1;
                        int live_d = 0;
                        int live_di = -1;
                        if (af_live_ptr_disp(fn, ssa_def, ra, inst->a,
                                             &live_v, &live_d))
                            live_di = (live_v >= 0) ? ssa_def[live_v] : -1;
                        if (live_di >= 0
                            && live_v >= 0 && live_v < fn->next_value_id
                            && needed && needed[live_v]
                            && !(fused_skip && fused_skip[live_di])
                            && !(skip_body && skip_body[live_di])) {
                            int live_r = gp_home(ra, live_v);
                            emit_load_disp(&out->text, dst_gp, live_r, live_d,
                                           inst->width, inst->is_unsigned);
                        } else {
                        int idx_r = af_idx >= 0
                                    ? ensure_index(&out->text, af_idx, ra) : -1;
                        if (abs_ok) {
                            size_t patch = emit_load_abs32(
                                &out->text, dst_gp, idx_r, af_sc,
                                inst->width, inst->is_unsigned);
                            emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                  gsym, af_disp);
                        } else {
                            int base_r = af_sib_base_reg(&out->text, af_base,
                                                         idx_r, ra);
                            if (af_idx >= 0)
                                emit_load_sib(&out->text, dst_gp, base_r,
                                              idx_r, af_sc, af_disp,
                                              inst->width, inst->is_unsigned);
                            else
                                emit_load_disp(&out->text, dst_gp, base_r,
                                               af_disp, inst->width,
                                               inst->is_unsigned);
                        }
                        }
                    } else if (rip_sym >= 0) {
                        size_t patch = emit_load_rip_w(&out->text, dst_gp,
                                                       inst->width, inst->is_unsigned);
                        emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                              rip_sym, -4);
                    } else if (tls_sym >= 0) {
                        size_t patch = emit_load_fs_tpoff(&out->text, dst_gp,
                                                          inst->width, inst->is_unsigned);
                        emit_module_add_reloc(out, patch, R_X86_64_TPOFF32,
                                              tls_sym, 0);
                    } else
                        emit_load_via_ptr(&out->text, dst_gp, ptr_r,
                                          inst->width, inst->is_unsigned);
                    if (dr < 0)
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                }
                break;
            }

            case IR_STORE_PTR: {
                int ptr_off = 0;
                int folded = fold_ptr_off(fn, ssa_def, alloca_off, inst->a, &ptr_off, 0);
                IRValue af_base = -1, af_idx = -1;
                int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                int af_sole = inst->a < 0 || raw_uses[inst->a] <= 1;
                int af_adj = inst->a >= 0 && inst->a < fn->next_value_id
                             && ssa_def[inst->a] >= 0
                             && cg_real_delta(fn, ssa_def[inst->a], j) == 0
                             && af_sole;
                if (!af_adj && ptr_rmw_op[j] != 0 && inst->a >= 0
                    && inst->a < fn->next_value_id && raw_uses[inst->a] == 2
                    && ssa_def[inst->a] >= 0 && j >= 3
                    && cg_real_delta(fn, ssa_def[inst->a], j) == 2) {
                    af_adj = 1;
                }
                {
                    int fp_scalar = value_is_float_class(fn, inst->b)
                                    && (inst->width == 4 || inst->width == 8);
                    int gp_scalar = !value_is_float_class(fn, inst->b)
                                    && !value_is_ld(fn, inst->b)
                                    && (inst->width == 1 || inst->width == 2
                                        || inst->width == 4 || inst->width == 8);
                    if (!folded && (gp_scalar || fp_scalar)) {
                        if (local_abs_af(ir, fn, ssa_def, alloca_off, inst->a,
                                         &af_base, &af_idx, &af_sc, &af_disp))
                            af_kind = AF_SIB;
                        else {
                            int k = classify_ptr_addr(fn, ssa_def, alloca_off,
                                                      inst->a, &af_base, &af_idx,
                                                      &af_sc, &af_disp);
                            if (k == AF_RBP_IDX
                                || (k != AF_NONE
                                    && (af_adj || af_disp_only_ok(fn, ssa_def, inst->a, af_base, af_idx))))
                                af_kind = k;
                        }
                    }
                }
                if (af_kind != AF_NONE && af_idx >= 0) {
                    IRValue inner = af_idx;
                    int psc = 0;
                    if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                        af_idx = inner;
                        af_sc = psc;
                    }
                }
                const char *rip_gn = NULL;
                int rip_sym = -1;
                int tls_sym = -1;
                if (!folded && af_kind == AF_NONE
                    && !value_is_float_class(fn, inst->b) && !value_is_ld(fn, inst->b)
                    && (inst->width == 1 || inst->width == 2 || inst->width == 4
                        || inst->width == 8)) {
                    rip_gn = peel_gaddr_name_unique(fn, ssa_def, inst->a);
                    if (rip_gn && gaddr_is_local_abs(ir, rip_gn)) {
                        rip_sym = emit_module_find_symbol(out, rip_gn);
                        if (rip_sym < 0 || out->syms[rip_sym].shndx == SECT_UNDEF)
                            rip_sym = -1;
                    } else {
                        rip_gn = NULL;
                        const char *tgn = peel_gaddr_tls_name_unique(fn, ssa_def, inst->a);
                        if (tgn) tls_le_ok(out, tgn, &tls_sym);
                    }
                }
                int ptr_r = REG_RCX;
                if (!folded && af_kind == AF_NONE && rip_sym < 0 && tls_sym < 0)
                    ptr_r = ensure_ptr(&out->text, inst->a, ra,
                                       inst->width <= 8 && !value_is_ld(fn, inst->b));
                if (ptr_rmw_op[j] != 0) {
                    uint8_t op = ptr_rmw_op[j];
                    IRValue ov = ptr_rmw_val[j];
                    int ohome = gp_home(ra, ov);
                    if (af_kind == AF_RBP_IDX) {
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        int vr = (ohome >= 0 && ohome != REG_RSP && ohome != idx_r)
                                 ? ohome : ((idx_r == REG_RAX) ? REG_RDX : REG_RAX);
                        if (vr != ohome) ensure_reg(&out->text, ov, vr, ra);
                        if (af_idx >= 0)
                            emit_arith_r_sib(&out->text, op, REG_RBP, idx_r,
                                             af_sc, af_disp, vr, inst->width);
                        else
                            emit_arith_r_disp_w(&out->text, op, REG_RBP, vr,
                                                af_disp, inst->width);
                    } else if (af_kind == AF_SIB) {
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        int base_r = af_sib_base_reg(&out->text, af_base, idx_r, ra);
                        int vr = (ohome >= 0 && ohome != REG_RSP && ohome != base_r && ohome != idx_r)
                                 ? ohome : REG_RDX;
                        if (vr == base_r || vr == idx_r) vr = REG_RAX;
                        if (vr == base_r || vr == idx_r) vr = REG_RCX;
                        if (vr != ohome) ensure_reg(&out->text, ov, vr, ra);
                        if (af_idx >= 0)
                            emit_arith_r_sib(&out->text, op, base_r, idx_r,
                                             af_sc, af_disp, vr, inst->width);
                        else
                            emit_arith_r_disp_w(&out->text, op, base_r, vr,
                                                af_disp, inst->width);
                    } else {
                        int vr = (ohome >= 0 && ohome != REG_RSP && ohome != ptr_r)
                                 ? ohome : ((ptr_r == REG_RAX) ? REG_RDX : REG_RAX);
                        if (vr != ohome) ensure_reg(&out->text, ov, vr, ra);
                        emit_arith_r_via_ptr(&out->text, op, ptr_r, vr, inst->width);
                    }
                    break;
                }
                if (value_is_ld(fn, inst->b)) {
                    {
    int __ix = x87_find(&x87, inst->b);
    if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
    else if (__ix < 0) {
        if (x87.depth >= X87_MAX_DEPTH)
            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->b, ld_off);
        x87_note_push(&x87, inst->b);
    }
}
                    /* STORE_PTR pops st0 into *ptr.  If a later FPTOSI still
                     * needs src, mirror ld_off[src] first (printf/strtod). */
                    /* Popping st0 for the store; any other use reloads ld_off. */
                    if (inst->b >= 0 && raw_uses && raw_uses[inst->b] > 1
                        && !ld_is_const(fn, ssa_def, inst->b)
                        && ld_off[inst->b] != 0) {
                        emit_x87_fld_sti(&out->text, 0);
                        x87_note_push(&x87, inst->b);
                        emit_ld_store(&out->text, inst->b, ld_off);
                        x87_note_pop(&x87);
                    }
                    if (folded)
                        emit_x87_fstpt_disp(&out->text, REG_RBP, ptr_off);
                    else {
                        ensure_reg(&out->text, inst->a, REG_RCX, ra);
                        emit_byte(&out->text, 0xDB);
                        emit_modrm(&out->text, 0, 7, REG_RCX & 7);
                    }
                    x87_note_pop(&x87); /* fstpt popped */
                } else if (value_is_float_class(fn, inst->b)) {
                    ensure_reg_xmm(&out->text, inst->b, XMM_SCRATCH0, ra_xmm,
                                   gp_spill_area);
                    if (inst->width >= 64) {
                        if (folded)
                            {
                                int __fo = ptr_off;
                                int __fb = frame_reg_for(&__fo);
                                emit_evex_vmovups_mem(&out->text, XMM_SCRATCH0, __fb, __fo, 1);
                            }
                        else
                            emit_evex_vmovups_via_ptr(&out->text, XMM_SCRATCH0, ptr_r, 1);
                    } else if (inst->width >= 32) {
                        if (folded)
                            {
                                int __fo = ptr_off;
                                int __fb = frame_reg_for(&__fo);
                                emit_vmovups_mem(&out->text, XMM_SCRATCH0, __fb, __fo, 1);
                            }
                        else
                            emit_vmovups_via_ptr(&out->text, XMM_SCRATCH0, ptr_r, 1);
                    } else if (inst->width == 16) {
                        if (folded)
                            emit_movups_store_disp(&out->text, REG_RBP, XMM_SCRATCH0, ptr_off);
                        else
                            emit_movups_store_via_ptr(&out->text, ptr_r, XMM_SCRATCH0);
                    } else {
                        int is_float = (inst->width == 4);
                        if (folded)
                            emit_sse_store_disp(&out->text, REG_RBP, XMM_SCRATCH0,
                                                ptr_off, is_float);
                        else if (af_kind == AF_RBP_IDX) {
                            int idx_r = af_idx >= 0
                                        ? ensure_index(&out->text, af_idx, ra) : -1;
                            if (af_idx >= 0)
                                emit_sse_store_sib(&out->text, REG_RBP, idx_r,
                                                   af_sc, af_disp, XMM_SCRATCH0,
                                                   is_float);
                            else
                                emit_sse_store_disp(&out->text, REG_RBP,
                                                    XMM_SCRATCH0, af_disp, is_float);
                        } else if (af_kind == AF_SIB) {
                            const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                            int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                       ? emit_module_find_symbol(out, gn) : -1;
                            int abs_ok = gsym >= 0
                                         && out->syms[gsym].shndx != SECT_UNDEF;
                            int idx_r = af_idx >= 0
                                        ? ensure_index(&out->text, af_idx, ra) : -1;
                            if (abs_ok) {
                                size_t patch = emit_sse_store_abs32(
                                    &out->text, XMM_SCRATCH0, idx_r, af_sc,
                                    is_float);
                                emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                      gsym, af_disp);
                            } else {
                                int base_r = af_sib_base_reg(&out->text, af_base,
                                                             idx_r, ra);
                                if (af_idx >= 0)
                                    emit_sse_store_sib(&out->text, base_r, idx_r,
                                                       af_sc, af_disp, XMM_SCRATCH0,
                                                       is_float);
                                else
                                    emit_sse_store_disp(&out->text, base_r,
                                                        XMM_SCRATCH0, af_disp,
                                                        is_float);
                            }
                        } else
                            emit_sse_store_via_ptr(&out->text, ptr_r, XMM_SCRATCH0,
                                                   is_float);
                    }
                } else if (mem_rmw_gname[j] && mem_rmw_idx[j] >= 0
                           && mem_rmw[j] >= 1
                           && (inst->width == 1 || inst->width == 2
                               || inst->width == 4)) {
                    /* Indexed abs32 RMW (clear_prime andb, matmul addl,
                     * struct/align xorl, width-2 addw).  Rematerialize the
                     * mask first — its RA home may be stale after the fused
                     * ALU. */
                    int gsym = emit_module_find_symbol(out, mem_rmw_gname[j]);
                    IRValue ix = mem_rmw_idx[j];
                    int isc = mem_rmw_sc[j];
                    IRValue inner = ix;
                    int psc = 0;
                    if (peel_sib_scale(fn, ssa_def, ix, &inner, &psc)) {
                        ix = inner;
                        isc = psc;
                    }
                    if (gsym >= 0 && out->syms[gsym].shndx != SECT_UNDEF) {
                        size_t patch;
                        if (mem_rmw[j] <= 7) {
                            int idx_r = REG_RSI;
                            if (!remat_rmw_operand(&out->text, fn, ssa_def, ra,
                                                   alloca_off, ix, idx_r, 0))
                                idx_r = ensure_index(&out->text, ix, ra);
                            else {
                                emit_rex_wrb(&out->text, 1, idx_r, idx_r);
                                emit_byte(&out->text, 0x63); /* movsxd */
                                emit_modrm(&out->text, 3, idx_r & 7, idx_r & 7);
                            }
                            patch = emit_arith_imm_abs32(
                                &out->text, mem_rmw[j] - 1, mem_rmw_imm[j],
                                idx_r, isc, inst->width);
                        } else {
                            IRValue ov = (IRValue)mem_rmw_imm[j];
                            /* Index first so remat of i*N+j can use RAX/RDX
                             * as scratch; then the operand into RAX. */
                            int idx_r = REG_RSI;
                            if (!remat_rmw_operand(&out->text, fn, ssa_def, ra,
                                                   alloca_off, ix, idx_r, 0)) {
                                idx_r = ensure_index(&out->text, ix, ra);
                            } else {
                                /* cltq-equivalent for signed i>>3 index. */
                                emit_rex_wrb(&out->text, 1, idx_r, idx_r);
                                emit_byte(&out->text, 0x63); /* movsxd */
                                emit_modrm(&out->text, 3, idx_r & 7, idx_r & 7);
                            }
                            int val_r = REG_RAX;
                            if (idx_r == val_r) val_r = REG_RDX;
                            if (!remat_rmw_operand(&out->text, fn, ssa_def, ra,
                                                   alloca_off, ov, val_r, 0))
                                ensure_reg(&out->text, ov, val_r, ra);
                            if (val_r == idx_r) {
                                emit_mov_rr(&out->text, REG_RDX, val_r);
                                val_r = REG_RDX;
                            }
                            patch = emit_arith_r_abs32(
                                &out->text, mem_rmw[j] - 10, val_r, idx_r, isc,
                                inst->width);
                        }
                        emit_module_add_reloc(out, patch, R_X86_64_32S,
                                              gsym, mem_rmw_disp[j]);
                    }
                } else if (!mem_rmw_gname[j] && mem_rmw_idx[j] >= 0
                           && mem_rmw[j] >= 1 && inst->width == 1) {
                    /* Indexed frame byte RMW: add/xor %regb, disp(%rbp,%idx,s)
                     * (pun / union lane updates).  ensure_reg — not remat —
                     * so a live operand LOAD is not dropped. */
                    IRValue ix = mem_rmw_idx[j];
                    int isc = mem_rmw_sc[j];
                    int idisp = mem_rmw_disp[j];
                    IRValue inner = ix;
                    int psc = 0;
                    if (peel_sib_scale(fn, ssa_def, ix, &inner, &psc)) {
                        ix = inner;
                        isc = psc;
                    }
                    int idx_r = ensure_index(&out->text, ix, ra);
                    if (mem_rmw[j] <= 7) {
                        emit_arith_imm_sib_w(&out->text, mem_rmw[j] - 1,
                                             REG_RBP, idx_r, isc, idisp,
                                             mem_rmw_imm[j], inst->width);
                    } else {
                        IRValue ov = (IRValue)mem_rmw_imm[j];
                        int ohome = gp_home(ra, ov);
                        int vr = (ohome >= 0 && ohome != REG_RSP && ohome != idx_r)
                                 ? ohome : ((idx_r == REG_RAX) ? REG_RDX : REG_RAX);
                        if (vr != ohome) ensure_reg(&out->text, ov, vr, ra);
                        emit_arith_r_sib(&out->text, (uint8_t)(mem_rmw[j] - 10),
                                         REG_RBP, idx_r, isc, idisp, vr,
                                         inst->width);
                    }
                } else if (af_kind == AF_RBP_IDX) {
                    int idx_r = af_idx >= 0
                                ? ensure_index(&out->text, af_idx, ra) : -1;
                    int bhome = store_val_reg(ra, inst->b);
                    int val_r;
                    if (bhome >= 0 && bhome != REG_RSP && bhome != idx_r)
                        val_r = bhome;
                    else {
                        val_r = REG_RAX;
                        if (idx_r == val_r) val_r = REG_RDX;
                        ensure_reg(&out->text, inst->b, val_r, ra);
                    }
                    if (af_idx >= 0)
                        emit_store_sib(&out->text, REG_RBP, idx_r, af_sc, af_disp,
                                       val_r, inst->width);
                    else
                        emit_store_disp(&out->text, REG_RBP, val_r, af_disp,
                                        inst->width);
                } else if (af_kind == AF_SIB) {
                    const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                    int gsym = (gn && gaddr_is_local_abs(ir, gn))
                               ? emit_module_find_symbol(out, gn) : -1;
                    int abs_ok = gsym >= 0
                                 && out->syms[gsym].shndx != SECT_UNDEF;
                    int idx_r = af_idx >= 0
                                ? ensure_index(&out->text, af_idx, ra) : -1;
                    if (abs_ok && store_imm[j]
                        && (inst->width == 1 || inst->width == 4)) {
                        int64_t immv = 0;
                        IRValue cur = inst->b;
                        for (int depth = 0; depth < 4; depth++) {
                            if (ssa_const_imm(fn, ssa_def, cur, &immv)) break;
                            if (cur < 0 || cur >= fn->next_value_id
                                || ssa_def[cur] < 0) break;
                            const IRInst *d = &fn->insts.data[ssa_def[cur]];
                            if (d->op != IR_ZEXT && d->op != IR_SEXT
                                && d->op != IR_TRUNC && d->op != IR_COPY)
                                break;
                            cur = d->a;
                        }
                        size_t patch = emit_store_imm_abs32(
                            &out->text, (int32_t)immv, idx_r, af_sc,
                            inst->width);
                        emit_module_add_reloc(out, patch, R_X86_64_32S,
                                              gsym, af_disp);
                    } else {
                        int bhome = store_val_reg(ra, inst->b);
                        if (abs_ok) {
                            int val_r;
                            if (bhome >= 0 && bhome != REG_RSP && bhome != idx_r) {
                                val_r = bhome;
                            } else {
                                val_r = REG_RDX;
                                if (idx_r == val_r) val_r = REG_RAX;
                                ensure_reg(&out->text, inst->b, val_r, ra);
                            }
                            size_t patch = emit_store_abs32(
                                &out->text, val_r, idx_r, af_sc, inst->width);
                            emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                  gsym, af_disp);
                        } else {
                            int base_r = af_sib_base_reg(&out->text, af_base,
                                                         idx_r, ra);
                            int val_r;
                            if (bhome >= 0 && bhome != REG_RSP && bhome != idx_r
                                && (bhome != base_r || inst->b == af_base)) {
                                val_r = bhome;
                            } else {
                                val_r = REG_RDX;
                                if (val_r == idx_r || val_r == base_r) val_r = REG_RAX;
                                if (val_r == idx_r || val_r == base_r) val_r = REG_RCX;
                                ensure_reg(&out->text, inst->b, val_r, ra);
                            }
                            if (af_idx >= 0)
                                emit_store_sib(&out->text, base_r, idx_r, af_sc,
                                               af_disp, val_r, inst->width);
                            else
                                emit_store_disp(&out->text, base_r, val_r,
                                                af_disp, inst->width);
                        }
                    }
                } else if (folded && mem_rmw[j] >= 1 && mem_rmw[j] <= 7) {
                    emit_arith_imm_disp_w(&out->text, mem_rmw[j] - 1, REG_RBP,
                                          mem_rmw_imm[j], ptr_off, inst->width);
                } else if (folded && mem_rmw[j] >= 10) {
                    IRValue ov = (IRValue)mem_rmw_imm[j];
                    ensure_reg(&out->text, ov, REG_RAX, ra);
                    emit_arith_r_disp_w(&out->text, mem_rmw[j] - 10, REG_RBP,
                                        REG_RAX, ptr_off, inst->width);
                } else if (mem_rmw_gname[j] && mem_rmw_idx[j] < 0
                           && mem_rmw[j] >= 1 && mem_rmw[j] <= 7) {
                    int gsym = emit_module_find_symbol(out, mem_rmw_gname[j]);
                    if (gsym >= 0 && out->syms[gsym].shndx != SECT_UNDEF) {
                        int32_t imm = mem_rmw_imm[j];
                        size_t patch;
                        int addend;
                        if (inst->width == 1) {
                            patch = emit_arith_imm8_rip(
                                &out->text, mem_rmw[j] - 1, imm);
                            addend = -5; /* disp32 then imm8 */
                        } else if (inst->width == 2) {
                            patch = emit_arith_imm16_rip(
                                &out->text, mem_rmw[j] - 1, imm);
                            /* disp32 then imm8 (-5) or imm16 (-6). */
                            addend = (imm >= -128 && imm <= 127) ? -5 : -6;
                        } else {
                            patch = emit_arith_imm32_rip(
                                &out->text, mem_rmw[j] - 1, imm);
                            /* disp32 is followed by imm8 (-5) or imm32 (-8). */
                            addend = (imm >= -128 && imm <= 127) ? -5 : -8;
                        }
                        emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                              gsym, addend);
                    }
                } else if (mem_rmw_gname[j] && mem_rmw_idx[j] < 0
                           && mem_rmw[j] >= 10) {
                    int gsym = emit_module_find_symbol(out, mem_rmw_gname[j]);
                    IRValue ov = (IRValue)mem_rmw_imm[j];
                    ensure_reg(&out->text, ov, REG_RAX, ra);
                    if (gsym >= 0 && out->syms[gsym].shndx != SECT_UNDEF) {
                        size_t patch;
                        if (inst->width == 1)
                            patch = emit_arith_r8_rip(
                                &out->text, mem_rmw[j] - 10, REG_RAX);
                        else if (inst->width == 2)
                            patch = emit_arith_r16_rip(
                                &out->text, mem_rmw[j] - 10, REG_RAX);
                        else
                            patch = emit_arith_r32_rip(
                                &out->text, mem_rmw[j] - 10, REG_RAX);
                        emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                              gsym, -4);
                    }
                } else if (folded && store_imm[j]) {
                    int64_t immv = 0;
                    IRValue cur = inst->b;
                    for (int depth = 0; depth < 4; depth++) {
                        if (ssa_const_imm(fn, ssa_def, cur, &immv)) break;
                        if (cur < 0 || cur >= fn->next_value_id
                            || ssa_def[cur] < 0) break;
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op != IR_ZEXT && d->op != IR_SEXT
                            && d->op != IR_TRUNC && d->op != IR_COPY)
                            break;
                        cur = d->a;
                    }
                    emit_store_imm_disp(&out->text, REG_RBP, (int32_t)immv,
                                        ptr_off, inst->width);
                } else if (rip_sym >= 0 && store_imm[j]
                           && (inst->width == 1 || inst->width == 4)) {
                    int64_t immv = 0;
                    IRValue cur = inst->b;
                    for (int depth = 0; depth < 4; depth++) {
                        if (ssa_const_imm(fn, ssa_def, cur, &immv)) break;
                        if (cur < 0 || cur >= fn->next_value_id
                            || ssa_def[cur] < 0) break;
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op != IR_ZEXT && d->op != IR_SEXT
                            && d->op != IR_TRUNC && d->op != IR_COPY)
                            break;
                        cur = d->a;
                    }
                    size_t patch = emit_store_imm_rip(&out->text, (int32_t)immv,
                                                      inst->width);
                    /* disp32 then imm8 (-5) or imm32 (-8). */
                    int addend = (inst->width == 1) ? -5 : -8;
                    emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                          rip_sym, addend);
                } else if (tls_sym >= 0 && store_imm[j] && inst->width == 4) {
                    int64_t immv = 0;
                    IRValue cur = inst->b;
                    for (int depth = 0; depth < 4; depth++) {
                        if (ssa_const_imm(fn, ssa_def, cur, &immv)) break;
                        if (cur < 0 || cur >= fn->next_value_id
                            || ssa_def[cur] < 0) break;
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op != IR_ZEXT && d->op != IR_SEXT
                            && d->op != IR_TRUNC && d->op != IR_COPY)
                            break;
                        cur = d->a;
                    }
                    size_t patch = emit_store_imm32_fs_tpoff(&out->text,
                                                             (int32_t)immv);
                    emit_module_add_reloc(out, patch, R_X86_64_TPOFF32,
                                          tls_sym, 0);
                } else if (rip_sym >= 0) {
                    int bhome = store_val_reg(ra, inst->b);
                    int vr = (bhome >= 0 && bhome != REG_RSP) ? bhome : REG_RAX;
                    if (vr != bhome) ensure_reg(&out->text, inst->b, vr, ra);
                    size_t patch = emit_store_rip_w(&out->text, vr,
                                                    inst->width);
                    emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                          rip_sym, -4);
                } else if (tls_sym >= 0) {
                    ensure_reg(&out->text, inst->b, REG_RAX, ra);
                    size_t patch = emit_store_fs_tpoff(&out->text, REG_RAX,
                                                       inst->width);
                    emit_module_add_reloc(out, patch, R_X86_64_TPOFF32,
                                          tls_sym, 0);
                } else if (!folded && store_imm[j]) {
                    /* Constant into *(GP ptr): movb/w/l/q $imm, (%ptr).
                     * Skips materializing the CONST into a scratch. */
                    int64_t immv = 0;
                    IRValue cur = inst->b;
                    for (int depth = 0; depth < 4; depth++) {
                        if (ssa_const_imm(fn, ssa_def, cur, &immv)) break;
                        if (cur < 0 || cur >= fn->next_value_id
                            || ssa_def[cur] < 0) break;
                        const IRInst *d = &fn->insts.data[ssa_def[cur]];
                        if (d->op != IR_ZEXT && d->op != IR_SEXT
                            && d->op != IR_TRUNC && d->op != IR_COPY)
                            break;
                        cur = d->a;
                    }
                    emit_store_imm_via_ptr(&out->text, ptr_r, (int32_t)immv,
                                           inst->width);
                } else {
                    /* Prefer the value's GP home so `add; mov home; store`
                     * does not bounce through %rax (init hot loop). */
                    int bhome = store_val_reg(ra, inst->b);
                    int val_r;
                    if (bhome >= 0 && bhome != REG_RSP && (folded || bhome != ptr_r))
                        val_r = bhome;
                    else {
                        val_r = (ptr_r == REG_RAX) ? REG_RDX : REG_RAX;
                        ensure_reg(&out->text, inst->b, val_r, ra);
                    }
                    if (folded)
                        emit_store_disp(&out->text, REG_RBP, val_r, ptr_off,
                                        inst->width);
                    else
                        emit_store_via_ptr(&out->text, ptr_r, val_r, inst->width);
                }
                break;
            }

            case IR_VNARROW: {
                /* 8-wide kernel, or a true 16-wide unpack/pack when imm==16.
                 * The 32-byte compiler-created slot is only used when we
                 * do not have enough free XMM registers to hold the
                 * running word vectors. */
                if (inst->call_nargs >= 3) {
                    IRValue short_dst = inst->call_args[0];
                    IRValue round = inst->call_args[1];
                    IRValue tmp = inst->call_args[2];
                    int tmp_off = 0;
                    int tmp_base = REG_RBP;
                    int tmp_folded = fold_ptr_off(fn, ssa_def, alloca_off,
                                                  tmp, &tmp_off, 0);
                    if (!tmp_folded) {
                        ensure_reg(&out->text, tmp, REG_RDX, ra);
                        tmp_base = REG_RDX;
                        tmp_off = 0;
                    }
                    int reserved = tmp_folded ? -1 : REG_RDX;
                    int nchunk = (inst->imm == 16) ? 2 : 1;
                    char used[16];
                    memset(used, 0, sizeof(used));
                    used[XMM_SCRATCH0] = 1;
                    used[XMM_SCRATCH1] = 1;
                    const RAResult *xra = (const RAResult *)fn->ra_xmm;
                    if (xra) {
                        for (int v = 0; v < xra->num_values; v++) {
                            int xr = xra->reg[v];
                            if (xr >= 0 && xr < 16) used[xr] = 1;
                        }
                    }
                    int free_xmm[14], nfree = 0;
                    for (int xr = 0; xr < 14; xr++)
                        if (!used[xr]) free_xmm[nfree++] = xr;

                    /* Prefer a single 16-wide kernel: 9 temps + a held
                     * broadcast of the invariant round. */
                    if (inst->imm == 16 && nfree >= 10) {
                        int R = free_xmm[9];
                        vnarrow_broadcast_round(&out->text, ra, round,
                                                reserved, R);
                        emit_vnarrow16_regs(&out->text, ra, inst->a, inst->b,
                                            inst->c, inst->d, inst->dst,
                                            short_dst, reserved, R, free_xmm);
                        break;
                    }

                    int hold_t = (nfree >= 2) ? free_xmm[0] : -1;
                    int hold_u = (nfree >= 2) ? free_xmm[1] : -1;
                    int hold_r = (nfree >= 3) ? free_xmm[2] : -1;
                    if (hold_r >= 0)
                        vnarrow_broadcast_round(&out->text, ra, round,
                                                reserved, hold_r);
                    for (int ch = 0; ch < nchunk; ch++) {
                    int bdisp = ch * 8;
                    int sdisp = ch * 16;
                    if (hold_t >= 0 && hold_u >= 0) {
                        emit_vnarrow_regs(&out->text, ra, inst->a, inst->b,
                                          inst->c, inst->d, inst->dst, short_dst,
                                          round, bdisp, sdisp, reserved,
                                          hold_t, hold_u, hold_r);
                        continue;
                    }

                    int rs = vnarrow_base(&out->text, inst->a, ra, REG_RAX,
                                          reserved);
                    emit_vec_load_xmm_disp(&out->text, XMM_SCRATCH0, rs,
                                           bdisp, 8);
                    emit_sse_int_rr(&out->text, 0xEF, XMM_SCRATCH1,
                                    XMM_SCRATCH1); /* pxor */
                    emit_sse_int_rr(&out->text, 0x64, XMM_SCRATCH1,
                                    XMM_SCRATCH0); /* pcmpgtb */
                    emit_sse_int_rr(&out->text, 0x60, XMM_SCRATCH0,
                                    XMM_SCRATCH1); /* punpcklbw */
                    int rt = vnarrow_base(&out->text, inst->b, ra, REG_RCX,
                                          reserved);
                    emit_vec_load_xmm_disp(&out->text, XMM_SCRATCH1, rt,
                                           sdisp, 16);
                    emit_sse_int_rr(&out->text, 0xFD, XMM_SCRATCH0,
                                    XMM_SCRATCH1); /* paddw */
                    emit_movups_store_disp(&out->text, tmp_base,
                                           XMM_SCRATCH0, tmp_off);

                    rs = vnarrow_base(&out->text, inst->c, ra, REG_RAX,
                                      reserved);
                    emit_vec_load_xmm_disp(&out->text, XMM_SCRATCH1, rs,
                                           bdisp, 8);
                    emit_sse_int_rr(&out->text, 0xEF, XMM_SCRATCH0,
                                    XMM_SCRATCH0); /* pxor */
                    emit_sse_int_rr(&out->text, 0x60, XMM_SCRATCH1,
                                    XMM_SCRATCH0); /* punpcklbw */
                    rt = vnarrow_base(&out->text, inst->d, ra, REG_RCX,
                                      reserved);
                    emit_vec_load_xmm_disp(&out->text, XMM_SCRATCH0, rt,
                                           sdisp, 16);
                    emit_sse_int_rr(&out->text, 0xFD, XMM_SCRATCH1,
                                    XMM_SCRATCH0); /* paddw */
                    emit_movups_store_disp(&out->text, tmp_base,
                                           XMM_SCRATCH1, tmp_off + 16);

                    emit_movups_load_disp(&out->text, XMM_SCRATCH0,
                                          tmp_base, tmp_off);
                    if (hold_r >= 0) {
                        emit_sse_mov_rr(&out->text, XMM_SCRATCH1, hold_r);
                    } else {
                        vnarrow_broadcast_round(&out->text, ra, round,
                                                reserved, XMM_SCRATCH1);
                    }
                    emit_sse_int_rr(&out->text, 0xFD, XMM_SCRATCH0,
                                    XMM_SCRATCH1); /* t + round */
                    emit_movups_load_disp(&out->text, XMM_SCRATCH1,
                                          tmp_base, tmp_off + 16);
                    emit_sse_int_rr(&out->text, 0xFD, XMM_SCRATCH1,
                                    XMM_SCRATCH0); /* u + t + round */
                    emit_sse_int_rr(&out->text, 0x75, XMM_SCRATCH0,
                                    XMM_SCRATCH0); /* pcmpeqw */
                    emit_sse_psrlw8(&out->text, XMM_SCRATCH0);
                    emit_sse_int_rr(&out->text, 0xDB, XMM_SCRATCH1,
                                    XMM_SCRATCH0); /* pand */
                    emit_sse_int_rr(&out->text, 0x67, XMM_SCRATCH1,
                                    XMM_SCRATCH1); /* packuswb */
                    rs = vnarrow_base(&out->text, inst->dst, ra, REG_RAX,
                                      reserved);
                    emit_vec_store_xmm_disp(&out->text, rs, XMM_SCRATCH1,
                                            bdisp, 8);

                    emit_movups_load_disp(&out->text, XMM_SCRATCH0,
                                          tmp_base, tmp_off);
                    rt = vnarrow_base(&out->text, inst->d, ra, REG_RCX,
                                      reserved);
                    emit_vec_load_xmm_disp(&out->text, XMM_SCRATCH1, rt,
                                           sdisp, 16);
                    emit_sse_int_rr(&out->text, 0xEF, XMM_SCRATCH0,
                                    XMM_SCRATCH1); /* pxor */
                    rs = vnarrow_base(&out->text, short_dst, ra, REG_RAX,
                                      reserved);
                    emit_vec_store_xmm_disp(&out->text, rs, XMM_SCRATCH0,
                                            sdisp, 16);
                    }
                }
                break;
            }

            case IR_VADD:
            case IR_VSUB:
            case IR_VMUL:
            case IR_VDIV:
            case IR_VBAND:
            case IR_VBOR:
            case IR_VBXOR: {
                /* Scratch is XMM14/XMM15 and RAX/RCX/RDX — never RDI/R8/R9
                 * or XMM0-13, which the allocator hands out to live SSA. */
                int vec_sz = inst->width;
                int elem_sz = (int)inst->imm;
                int is_float = inst->is_float;
                {
                    int off_a = 0, off_b = 0, off_d = 0;
                    int fa = fold_ptr_off(fn, ssa_def, alloca_off, inst->a,
                                         &off_a, 0);
                    int fb = fold_ptr_off(fn, ssa_def, alloca_off, inst->b,
                                         &off_b, 0);
                    int fd = 0;
                    IRValue dest_slot = -1;
                    for (size_t k = 0; k < j; k++) {
                        const IRInst *ad = &fn->insts.data[k];
                        if (ad->op == IR_ADDR && ad->dst == inst->dst
                            && ad->a >= 0 && ad->a < fn->next_value_id
                            && alloca_off[ad->a] != 0
                            && !alloca_dyn_align(fn, ssa_def, ad->a)) {
                            off_d = alloca_off[ad->a];
                            dest_slot = ad->a;
                            fd = 1;
                            break;
                        }
                    }
                    if (fa && fb && fd && vec_sz == 16
                        && !(inst->op == IR_VDIV
                             || (inst->op == IR_VMUL && !is_float
                                 && (elem_sz == 1 || elem_sz >= 8)))) {
                        /* movaps / packed mem-ops are alignment-sensitive
                         * (unaligned paddd mem #GPs on some hosts).  Prove
                         * 16-byte alloca alignment and a 16-multiple off
                         * for every operand that uses those encodings.
                         * Dest is proved from the ADDR's alloca, not
                         * inst->dst (the pointer SSA's def is this VADD
                         * only after it is recorded). */
                        int a_al = frame_off_sse_aligned(fn, ssa_def, alloca_off,
                                                         inst->a, off_a);
                        int b_al = frame_off_sse_aligned(fn, ssa_def, alloca_off,
                                                         inst->b, off_b);
                        int d_al = 0;
                        if (dest_slot >= 0 && ssa_def[dest_slot] >= 0
                            && (off_d & 15) == 0) {
                            const IRInst *al = &fn->insts.data[ssa_def[dest_slot]];
                            if (al->op == IR_ALLOCA && (int)al->imm == 16)
                                d_al = 1;
                        }
                        if (vec16_live_off == 0 || vec16_live_off != off_a) {
                            emit_vec16_move_disp(&out->text, XMM_SCRATCH0, REG_RBP,
                                                 off_a, 0, a_al);
                        }
                        if (b_al) {
                            /* Memory source still reads the slot (O0). */
                            emit_vec16_packed_op(&out->text, inst, XMM_SCRATCH0,
                                                 1, REG_RBP, off_b);
                        } else {
                            emit_vec16_move_disp(&out->text, XMM_SCRATCH1, REG_RBP,
                                                 off_b, 0, 0);
                            emit_vec16_packed_op(&out->text, inst, XMM_SCRATCH0,
                                                 0, XMM_SCRATCH1, 0);
                        }
                        /* If the next non-skipped instruction is a 16-byte folded
                         * vec op consuming this temp slot as its `a` operand and
                         * no other instruction in the function touches dest_slot,
                         * keep the result in XMM_SCRATCH0 and elide the store. */
                        int elide_store = 0;
                        if (dest_slot >= 0) {
                            size_t nj = j + 1;
                            while (nj < fn->insts.len) {
                                const IRInst *ni = &fn->insts.data[nj];
                                if (skip_body[nj] || fused_skip[nj]
                                    || ni->op == IR_DBG_VALUE
                                    || (ni->op == IR_ADDR && ni->dst >= 0
                                        && ni->dst < fn->next_value_id
                                        && !needed[ni->dst])) {
                                    nj++;
                                    continue;
                                }
                                break;
                            }
                            if (nj < fn->insts.len) {
                                const IRInst *ni = &fn->insts.data[nj];
                                int ni_vec = (ni->op == IR_VADD || ni->op == IR_VSUB
                                              || ni->op == IR_VMUL || ni->op == IR_VBAND
                                              || ni->op == IR_VBOR || ni->op == IR_VBXOR);
                                int n_off_a = 0, n_off_b = 0;
                                if (ni_vec && ni->width == 16
                                    && !(ni->op == IR_VMUL && !ni->is_float
                                         && ((int)ni->imm == 1 || (int)ni->imm >= 8))
                                    && fold_ptr_off(fn, ssa_def, alloca_off, ni->a, &n_off_a, 0)
                                    && n_off_a == off_d
                                    && fold_ptr_off(fn, ssa_def, alloca_off, ni->b, &n_off_b, 0)
                                    && n_off_b != off_d) {
                                    int n_fd = 0;
                                    for (size_t kk = 0; kk < nj; kk++) {
                                        const IRInst *ad = &fn->insts.data[kk];
                                        if (ad->op == IR_ADDR && ad->dst == ni->dst
                                            && ad->a >= 0 && ad->a < fn->next_value_id
                                            && alloca_off[ad->a] != 0
                                            && !alloca_dyn_align(fn, ssa_def, ad->a)) {
                                            n_fd = 1;
                                            break;
                                        }
                                    }
                                    if (n_fd) {
                                        /* Verify dest_slot is only referenced by j and nj. */
                                        int only_pair = 1;
                                        for (size_t kk = 0; kk < fn->insts.len && only_pair; kk++) {
                                            if (kk == j || kk == nj) continue;
                                            const IRInst *u = &fn->insts.data[kk];
                                            if (u->op == IR_ALLOCA && u->dst == dest_slot) continue;
                                            if (u->op == IR_DBG_VALUE) continue;
                                            if (u->op == IR_ADDR && u->a == dest_slot) {
                                                if (u->dst != inst->dst && u->dst != ni->a)
                                                    only_pair = 0;
                                                continue;
                                            }
                                            if (u->a == dest_slot || u->b == dest_slot
                                                || u->a == inst->dst || u->b == inst->dst
                                                || u->a == ni->a || u->b == ni->a)
                                                only_pair = 0;
                                        }
                                        if (only_pair) elide_store = 1;
                                    }
                                }
                            }
                        }
                        if (!elide_store) {
                            emit_vec16_move_disp(&out->text, XMM_SCRATCH0, REG_RBP,
                                                 off_d, 1, d_al);
                        }
                        vec16_live_off = off_d;
                        break;
                    }
                }
                vec16_live_off = 0;
                /* A vectorized integer MAC is represented as VMUL into a
                 * temporary followed immediately by VADD from that
                 * temporary into the destination.  Keep the product in
                 * XMM14 and fuse the consumer so the temporary does not
                 * round-trip through memory. */
                if (inst->op == IR_VMUL && !is_float && vec_sz == 16
                    && elem_sz == 4 && j + 1 < fn->insts.len
                    && !skip_body[j + 1]) {
                    const IRInst *ni = &fn->insts.data[j + 1];
                    if (ni->op == IR_VADD && ni->width == 16
                        && !ni->is_float && ni->imm == 4
                        && ni->b == inst->dst && ni->a == ni->dst
                        && ni->dst == ni->a) {
                        ensure_reg(&out->text, inst->a, REG_RAX, ra);
                        ensure_reg(&out->text, inst->b, REG_RCX, ra);
                        emit_vec_load_xmm(&out->text, XMM_SCRATCH0,
                                          REG_RAX, vec_sz);
                        emit_vec_load_xmm(&out->text, XMM_SCRATCH1,
                                          REG_RCX, vec_sz);
                        emit_byte(&out->text, 0x66);
                        emit_rex_wrb(&out->text, 0, XMM_SCRATCH0,
                                     XMM_SCRATCH1);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0x38);
                        emit_byte(&out->text, 0x40); /* pmulld */
                        emit_modrm(&out->text, 3, XMM_SCRATCH0,
                                   XMM_SCRATCH1);
                        ensure_reg(&out->text, ni->a, REG_RDX, ra);
                        emit_vec_load_xmm(&out->text, XMM_SCRATCH1,
                                          REG_RDX, vec_sz);
                        emit_byte(&out->text, 0x66);
                        emit_rex_wrb(&out->text, 0, XMM_SCRATCH1,
                                     XMM_SCRATCH0);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0xFE); /* paddd */
                        emit_modrm(&out->text, 3, XMM_SCRATCH1,
                                   XMM_SCRATCH0);
                        emit_vec_store_xmm(&out->text, REG_RDX,
                                           XMM_SCRATCH1, vec_sz);
                        skip_body[j + 1] = 1;
                        break;
                    }
                }
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                ensure_reg(&out->text, inst->b, REG_RCX, ra);
                if (inst->op == IR_VDIV
                    || (inst->op == IR_VMUL && !is_float
                        && (elem_sz == 1 || elem_sz >= 8))) {
                    /* SSE has no packed integer div, no packed byte mul, and
                     * no packed 64-bit mul of both lanes.  Scalarize using
                     * only reserved GP scratches, spilling the three
                     * pointers onto the stack across the imul/div. */
                    int n = elem_sz > 0 ? vec_sz / elem_sz : 0;
                    ensure_reg(&out->text, inst->dst, REG_RDX, ra);
                    emit_push_r(&out->text, REG_RAX); /* src_a */
                    emit_push_r(&out->text, REG_RCX); /* src_b */
                    emit_push_r(&out->text, REG_RDX); /* dst  */
                    for (int ei = 0; ei < n; ei++) {
                        int off = ei * elem_sz;
                        emit_load_disp(&out->text, REG_RAX, REG_RSP, 16, 8, 1);
                        if (off) emit_add_imm32(&out->text, REG_RAX, off);
                        emit_load_via_ptr(&out->text, REG_RAX, REG_RAX, elem_sz,
                                          inst->is_unsigned);
                        emit_load_disp(&out->text, REG_RCX, REG_RSP, 8, 8, 1);
                        if (off) emit_add_imm32(&out->text, REG_RCX, off);
                        emit_load_via_ptr(&out->text, REG_RCX, REG_RCX, elem_sz,
                                          inst->is_unsigned);
                        if (inst->op == IR_VMUL) {
                            emit_imul_rr(&out->text, REG_RAX, REG_RCX);
                            mask_to_width(&out->text, REG_RAX, elem_sz,
                                          inst->is_unsigned);
                        } else if (inst->is_unsigned) {
                            emit_xor_rr(&out->text, REG_RDX);
                            emit_rex_w(&out->text);
                            emit_byte(&out->text, 0xF7);
                            emit_byte(&out->text, 0xF1);
                        } else {
                            emit_cqto(&out->text);
                            emit_idiv_rcx(&out->text);
                        }
                        emit_load_disp(&out->text, REG_RCX, REG_RSP, 0, 8, 1);
                        if (off) emit_add_imm32(&out->text, REG_RCX, off);
                        emit_store_via_ptr(&out->text, REG_RCX, REG_RAX, elem_sz);
                    }
                    emit_add_rsp_imm32(&out->text, 24);
                    break;
                }
                emit_vec_load_xmm(&out->text, XMM_SCRATCH0, REG_RAX, vec_sz);
                emit_vec_load_xmm(&out->text, XMM_SCRATCH1, REG_RCX, vec_sz);
                /* Packed op: XMM14 = XMM14 op XMM15 */
                if (is_float) {
                    if (elem_sz >= 8) emit_byte(&out->text, 0x66);
                    emit_rex_wrb(&out->text, 0, XMM_SCRATCH0, XMM_SCRATCH1);
                    emit_byte(&out->text, 0x0F);
                    if (inst->op == IR_VADD) emit_byte(&out->text, 0x58);
                    else if (inst->op == IR_VSUB) emit_byte(&out->text, 0x5C);
                    else if (inst->op == IR_VMUL) emit_byte(&out->text, 0x59);
                    else if (inst->op == IR_VDIV) emit_byte(&out->text, 0x5E);
                    else if (inst->op == IR_VBAND) emit_byte(&out->text, 0x54);
                    else if (inst->op == IR_VBOR)  emit_byte(&out->text, 0x56);
                    else emit_byte(&out->text, 0x57);
                    emit_modrm(&out->text, 3, XMM_SCRATCH0, XMM_SCRATCH1);
                } else {
                    emit_byte(&out->text, 0x66);
                    emit_rex_wrb(&out->text, 0, XMM_SCRATCH0, XMM_SCRATCH1);
                    emit_byte(&out->text, 0x0F);
                    if (inst->op == IR_VBAND) {
                        emit_byte(&out->text, 0xDB);
                    } else if (inst->op == IR_VBOR) {
                        emit_byte(&out->text, 0xEB);
                    } else if (inst->op == IR_VBXOR) {
                        emit_byte(&out->text, 0xEF);
                    } else if (elem_sz == 1) {
                        emit_byte(&out->text,
                                  inst->op == IR_VSUB ? 0xF8 : 0xFC);
                    } else if (elem_sz == 2) {
                        if (inst->op == IR_VADD) emit_byte(&out->text, 0xFD);
                        else if (inst->op == IR_VSUB) emit_byte(&out->text, 0xF9);
                        else emit_byte(&out->text, 0xD5); /* pmullw */
                    } else if (elem_sz == 4) {
                        if (inst->op == IR_VMUL) {
                            emit_byte(&out->text, 0x38);
                            emit_byte(&out->text, 0x40);
                        } else {
                            emit_byte(&out->text, (inst->op == IR_VSUB) ? 0xFA : 0xFE);
                        }
                    } else {
                        emit_byte(&out->text, (inst->op == IR_VSUB) ? 0xFB : 0xD4);
                    }
                    emit_modrm(&out->text, 3, XMM_SCRATCH0, XMM_SCRATCH1);
                }
                ensure_reg(&out->text, inst->dst, REG_RAX, ra);
                emit_vec_store_xmm(&out->text, REG_RAX, XMM_SCRATCH0, vec_sz);
                break;
            }

            case IR_LABEL: {
                trunc_fwd_v = -1;
                /* Keep residency only at loop headers (backedge targets).
                 * Other joins flush so diamond/abs paths stay in sync. */
                int keep_lbl = (inst->imm >= 0 && inst->imm < nlabels
                                && x87_loop_hdr && x87_loop_hdr[inst->imm]
                                && x87.depth > 0);
                if (!keep_lbl)
                    x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                spill_fwd_hold = 0;
                last_mov_hold = 0;
                spill_fwd_clear();
                if (inst->imm >= 0 && inst->imm < nlabels) {
                    label_off[inst->imm] = out->text.len;
                }
                break;
            }

            case IR_BR: {
                if (x87.depth > 0) {
                    int br_lab = (int)inst->imm;
                    int br_back = (br_lab >= 0 && br_lab < nlabels
                                  && label_off[br_lab] != (size_t)-1);
                    if (!br_back)
                        x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    /* else keep stack across backedge */
                }

                /* Fall-through: next real insn is the target label.
                 * Skip IR_DBG_VALUE — markers emit no bytes, so -g must
                 * not force a jmp that plain builds omit. */
                size_t nbr = j + 1;
                while (nbr < fn->insts.len
                       && fn->insts.data[nbr].op == IR_DBG_VALUE)
                    nbr++;
                if (nbr < fn->insts.len
                    && fn->insts.data[nbr].op == IR_LABEL
                    && fn->insts.data[nbr].imm == inst->imm)
                    break;
                if (inst->imm >= 0 && inst->imm < nlabels
                    && label_off[inst->imm] != (size_t)-1
                    && emit_jmp_short_to(&out->text, label_off[inst->imm]))
                    break;
                size_t patch = emit_jmp_rel32(&out->text);
                size_t after = out->text.len;
                ADD_PATCH(patch, inst->imm, after);
                break;
            }

            case IR_CBR: {
                /* CBR: a = cond, imm = true_label, b = false_label.
                 * LD residency: keep x87 across backedge / header fall-through;
                 * flush only on the exit edge (inline or out-of-line stub).
                 * Fused compare: `cmp a,b; j<cc> true; jmp false`.
                 * Fused overflow: CF/OF still live from ADDO/SUBO/MULO —
                 * jc/jo directly (no setcc+test).  Else test 0/1 cond.
                 * When the true label is the next instruction, invert the
                 * condition and fall through (gcc -O0 shape). */
                uint8_t cc = 0x85; /* jne */
                if (alu_cbr_at[j] >= 0) {
                    const IRInst *alu = &fn->insts.data[alu_cbr_at[j]];
                    int ah = gp_home(ra, alu->dst);
                    int dest = (ah >= 0 && ah != REG_RSP) ? ah : REG_RAX;
                    isel_arith(&out->text, alu, fn, ssa_def, ra, alloca_off,
                               dest, 0, 1 /* need_flags */);
                    if (ah < 0)
                        spill_if_needed(&out->text, alu->dst, dest, ra);
                    cc = fused_inv_at[j] ? 0x84 /* je */ : 0x85 /* jne */;
                } else if (fused_ovf_at[j] >= 0) {
                    const IRInst *ovf = &fn->insts.data[fused_ovf_at[j]];
                    cc = ovf->is_unsigned ? 0x82 /* jb/jc */ : 0x80 /* jo */;
                } else if (fused_test_at[j] >= 0) {
                    const IRInst *band = &fn->insts.data[fused_test_at[j]];
                    if (j < ninst_f && fused_test_ld[j] >= 0) {
                        size_t ldi = (size_t)fused_test_ld[j];
                        const IRInst *ld = &fn->insts.data[ldi];
                        IRValue mask_v = fused_test_mask[j];
                        if (mask_v < 0) mask_v = band->b;
                        int ptr_off = 0;
                        int lfolded = fold_ptr_off(fn, ssa_def, alloca_off, ld->a,
                                                   &ptr_off, 0);
                        IRValue af_base = -1, af_idx = -1;
                        int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                        if (!lfolded) {
                            int af_sole = ld->a < 0 || raw_uses[ld->a] <= 1;
                            int af_adj = ld->a >= 0 && ld->a < fn->next_value_id
                                         && ssa_def[ld->a] >= 0
                                         && cg_real_delta(fn, ssa_def[ld->a], ldi) == 0
                                         && af_sole;
                            if (local_abs_af(ir, fn, ssa_def, alloca_off, ld->a,
                                             &af_base, &af_idx, &af_sc, &af_disp)) {
                                af_kind = AF_SIB;
                            } else {
                                int k = classify_ptr_addr(fn, ssa_def, alloca_off, ld->a,
                                                          &af_base, &af_idx, &af_sc, &af_disp);
                                if (k == AF_RBP_IDX
                                    || (k != AF_NONE
                                        && (af_adj || af_disp_only_ok(fn, ssa_def, ld->a,
                                                                      af_base, af_idx))))
                                    af_kind = k;
                            }
                            if (af_kind != AF_NONE && af_idx >= 0) {
                                IRValue inner = af_idx;
                                int psc = 0;
                                if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                                    af_idx = inner;
                                    af_sc = psc;
                                }
                            }
                        }
                        /* Rematerialize mask at the test site: SELECT arm
                         * setup (and other GP traffic) may have reused the
                         * mask home after BAND was fused away. */
                        int mr = REG_RSI;
                        if (!remat_testmem_mask(&out->text, fn, ssa_def, ra,
                                                alloca_off, mask_v, mr)) {
                            int mh = gp_home(ra, mask_v);
                            mr = (mh >= 0) ? mh : REG_RSI;
                            ensure_reg(&out->text, mask_v, mr, ra);
                        }
                        if (lfolded) {
                            emit_test_r8_disp(&out->text, REG_RBP, mr, ptr_off);
                        } else if (af_kind == AF_RBP_IDX) {
                            int idx_r = -1;
                            if (af_idx >= 0) {
                                idx_r = (mr == REG_RAX) ? REG_RDX : REG_RAX;
                                if (idx_r == mr) idx_r = REG_RCX;
                                if (!remat_testmem_index(&out->text, fn, ssa_def, ra,
                                                         alloca_off, af_idx, idx_r, 0))
                                    ensure_reg(&out->text, af_idx, idx_r, ra);
                            }
                            if (af_idx >= 0)
                                emit_test_r8_sib(&out->text, REG_RBP, idx_r, af_sc, mr,
                                                 af_disp);
                            else
                                emit_test_r8_disp(&out->text, REG_RBP, mr, af_disp);
                        } else if (af_kind == AF_SIB) {
                            const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                            int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                       ? emit_module_find_symbol(out, gn) : -1;
                            int abs_ok = gsym >= 0
                                         && out->syms[gsym].shndx != SECT_UNDEF;
                            int idx_r = -1;
                            if (af_idx >= 0) {
                                idx_r = (mr == REG_RAX) ? REG_RDX : REG_RAX;
                                if (idx_r == mr) idx_r = REG_RCX;
                                if (!remat_testmem_index(&out->text, fn, ssa_def, ra,
                                                         alloca_off, af_idx, idx_r, 0))
                                    ensure_reg(&out->text, af_idx, idx_r, ra);
                            }
                            if (abs_ok) {
                                size_t patch = emit_test_r8_abs32(&out->text, mr, idx_r, af_sc);
                                emit_module_add_reloc(out, patch, R_X86_64_32S, gsym, af_disp);
                            } else {
                                int base_r = af_sib_base_reg(&out->text, af_base, idx_r, ra);
                                if (mr == base_r || (idx_r >= 0 && mr == idx_r)) {
                                    int nm = REG_RAX;
                                    if (nm == base_r || nm == idx_r) nm = REG_RDX;
                                    if (nm == base_r || nm == idx_r) nm = REG_RCX;
                                    if (nm != mr) {
                                        emit_mov_rr(&out->text, nm, mr);
                                        mr = nm;
                                    }
                                }
                                if (af_idx >= 0)
                                    emit_test_r8_sib(&out->text, base_r, idx_r, af_sc, mr,
                                                     af_disp);
                                else
                                    emit_test_r8_disp(&out->text, base_r, mr, af_disp);
                            }
                        } else {
                            const char *rip_gn = peel_gaddr_name_unique(fn, ssa_def, ld->a);
                            int rip_sym = -1;
                            if (rip_gn && gaddr_is_local_abs(ir, rip_gn)) {
                                rip_sym = emit_module_find_symbol(out, rip_gn);
                                if (rip_sym < 0 || out->syms[rip_sym].shndx == SECT_UNDEF)
                                    rip_sym = -1;
                            }
                            if (rip_sym >= 0) {
                                size_t patch = emit_test_r8_rip(&out->text, mr);
                                emit_module_add_reloc(out, patch, R_X86_64_PC32, rip_sym, -4);
                            } else {
                                int ptr_r = ensure_ptr(&out->text, ld->a, ra, 1);
                                if (mr == ptr_r) {
                                    int nm = (ptr_r == REG_RAX) ? REG_RDX : REG_RAX;
                                    emit_mov_rr(&out->text, nm, mr);
                                    mr = nm;
                                }
                                emit_test_r8_via_ptr(&out->text, ptr_r, mr);
                            }
                        }
                        cc = fused_inv_at[j] ? 0x84 /* je */ : 0x85 /* jne */;
                    } else {
                    int bw = band->width > 0 ? band->width : 8;
                    int64_t bimm = 0;
                    IRValue bv = band->a;
                    if (ssa_const_imm_chain(fn, ssa_def, band->b, &bimm))
                        bv = band->a;
                    else if (ssa_const_imm_chain(fn, ssa_def, band->a, &bimm))
                        bv = band->b;
                    int ah = gp_home(ra, bv);
                    int ar = (ah >= 0) ? ah : REG_RAX;
                    ensure_reg(&out->text, bv, ar, ra);
                    int ew = bw;
                    int32_t enc = (int32_t)bimm;
                    if (!imm_fits_i32(bimm) && imm_fits_bitwise_u32(bimm)) {
                        ew = 4;
                        enc = (int32_t)(uint32_t)bimm;
                    } else if (bw == 8 && bimm >= 0 && bimm <= 0x7fffffffLL) {
                        ew = 4;
                    }
                    emit_test_imm_w(&out->text, ar, enc, ew);
                    cc = fused_inv_at[j] ? 0x84 /* je */ : 0x85 /* jne */;
                    }
                } else if (fused_cmp_at[j] >= 0) {
                    const IRInst *cmp = &fn->insts.data[fused_cmp_at[j]];
                    int cwidth = cmp->width > 0 ? cmp->width : 8;
                    int64_t cimmv = 0;
                    int cfb = ssa_const_imm(fn, ssa_def, cmp->b, &cimmv)
                              && imm_fits_i32(cimmv);
                    if (!cfb && cmp->b >= 0 && cmp->b < fn->next_value_id
                        && ssa_def[cmp->b] >= 0 && fused_skip[ssa_def[cmp->b]]) {
                        const IRInst *x = &fn->insts.data[ssa_def[cmp->b]];
                        if ((x->op == IR_ZEXT || x->op == IR_TRUNC
                             || x->op == IR_COPY)
                            && ssa_const_imm(fn, ssa_def, x->a, &cimmv)
                            && cimmv >= 0 && imm_fits_i32(cimmv))
                            cfb = 1;
                    }
                    /* cmpl $imm, off(%rbp) when a is a sole-use frame load.
                     * Same for a register/local pair: one side stays in its
                     * slot (gcc -O0 `cmp %eax, -4(%rbp)`). */
                    int a_off = 0, a_mem = 0;
                    int b_off = 0, b_mem = 0;
                    int a_rm_off = 0, a_rm = 0;
                    if (cfb && cmp->a >= 0
                        && cmp->a < fn->next_value_id
                        && raw_uses[cmp->a] == 1 && ssa_def[cmp->a] >= 0
                        && fused_skip[ssa_def[cmp->a]]) {
                        const IRInst *ld = &fn->insts.data[ssa_def[cmp->a]];
                        if ((ld->op == IR_LOAD || ld->op == IR_LOAD_PTR)
                            && ld->width == 4
                            && fold_ptr_off(fn, ssa_def, alloca_off, ld->a,
                                            &a_off, 0))
                            a_mem = 1;
                    }
                    if (!cfb && fused_cmp_mem[j] == 1) {
                        b_mem = 1;
                        b_off = fused_cmp_mem_off[j];
                    } else if (!cfb && fused_cmp_mem[j] == 2) {
                        a_rm = 1;
                        a_rm_off = fused_cmp_mem_off[j];
                    }
                    int ah = gp_home(ra, cmp->a);
                    int ar = (ah >= 0) ? ah : REG_RAX;
                    int bh = gp_home(ra, cmp->b);
                    int br = (bh >= 0) ? bh : REG_RCX;
                    if (!a_mem && !a_rm) {
                        ensure_reg(&out->text, cmp->a, ar, ra);
                        if (!cfb && !b_mem)
                            ensure_reg(&out->text, cmp->b, br, ra);
                    } else if (a_rm) {
                        ensure_reg(&out->text, cmp->b, br, ra);
                    }
                    /* ir_cmp_to_setcc yields the SETcc opcode (0x90+cc);
                     * jcc rel32 wants the near-branch opcode (0x80+cc). */
                    cc = (uint8_t)(0x80 | (ir_cmp_to_setcc(cmp->op, cmp->is_unsigned)
                                            & 0x0F));
                    if (fused_inv_at[j])
                        cc ^= 1;
                    if (a_mem)
                        emit_arith_imm32_disp(&out->text, 7, REG_RBP,
                                              (int32_t)cimmv, a_off);
                    else if (b_mem)
                        emit_cmp_r_disp(&out->text, ar, REG_RBP, b_off, cwidth);
                    else if (a_rm)
                        emit_cmp_disp_r(&out->text, REG_RBP, a_rm_off, br, cwidth);
                    else if (cfb && cimmv == 0)
                        emit_test_r_w(&out->text, ar, cwidth);
                    else if (cfb)
                        emit_cmp_imm_w(&out->text, ar, (int32_t)cimmv, cwidth);
                    else
                        emit_cmp_rr_w(&out->text, ar, br, cwidth);
                } else {
                    /* Prefer testing the cond's home (avoid rax bounce) and
                     * cmpl $0, mem for a sole-use frame load (gcc -O0). */
                    int cwidth = 8, c_off = 0, c_mem = 0;
                    if (inst->a >= 0 && inst->a < fn->next_value_id
                        && ssa_def[inst->a] >= 0) {
                        const IRInst *cd = &fn->insts.data[ssa_def[inst->a]];
                        if (cd->width > 0) cwidth = cd->width;
                        if (raw_uses[inst->a] == 1 && fused_skip[ssa_def[inst->a]]
                            && (cd->op == IR_LOAD || cd->op == IR_LOAD_PTR)
                            && cd->width == 4
                            && fold_ptr_off(fn, ssa_def, alloca_off, cd->a,
                                            &c_off, 0))
                            c_mem = 1;
                    }
                    if (c_mem) {
                        emit_arith_imm32_disp(&out->text, 7, REG_RBP, 0, c_off);
                    } else if (rax_holder == inst->a) {
                        emit_test_r_w(&out->text, REG_RAX, cwidth);
                        rax_holder = -1;
                    } else {
                        int ch = gp_home(ra, inst->a);
                        int tr = (ch >= 0) ? ch : REG_RAX;
                        ensure_reg(&out->text, inst->a, tr, ra);
                        emit_test_r_w(&out->text, tr, cwidth);
                    }
                }
                size_t ncbr = j + 1;
                while (ncbr < fn->insts.len
                       && fn->insts.data[ncbr].op == IR_DBG_VALUE)
                    ncbr++;
                int true_fall = (ncbr < fn->insts.len
                                 && fn->insts.data[ncbr].op == IR_LABEL
                                 && fn->insts.data[ncbr].imm == inst->imm);
                int false_fall = (ncbr < fn->insts.len
                                  && fn->insts.data[ncbr].op == IR_LABEL
                                  && (int)fn->insts.data[ncbr].imm == inst->b);
                int tlab_c = (int)inst->imm;
                int flab_c = inst->b;
                /* Fallthrough is a phi-COPY arm that only BRs to join, and the
                 * other arm's label follows it: skip the empty arm and branch
                 * straight to join so the long arm falls through
                 * (jne L; jmp J; L: → je J; L:). */
                if (false_fall && !true_fall) {
                    int chased = chase_identity_br_label(fn, ra, fused_skip,
                                                         label_alias, nlabels,
                                                         flab_c, 0);
                    if (chased != flab_c) {
                        size_t k = ncbr + 1;
                        while (k < fn->insts.len
                               && fn->insts.data[k].op == IR_DBG_VALUE)
                            k++;
                        /* Walk past the trivial false arm to the next LABEL. */
                        while (k < fn->insts.len) {
                            IROpcode op = fn->insts.data[k].op;
                            if (op == IR_DBG_VALUE || op == IR_COPY) { k++; continue; }
                            if (op == IR_BR) { k++; continue; }
                            break;
                        }
                        if (k < fn->insts.len
                            && fn->insts.data[k].op == IR_LABEL
                            && (int)fn->insts.data[k].imm == tlab_c) {
                            /* Skip emitting the false arm; branch to join. */
                            {
                                size_t _at = ncbr;
                                if (fused_skip) {
                                    for (size_t _i = _at; _i < k; _i++)
                                        fused_skip[_i] = 1;
                                }
                            }
                            flab_c = chased;
                            false_fall = 0;
                            true_fall = 1;
                        }
                    }
                } else if (true_fall && !false_fall) {
                    int chased = chase_identity_br_label(fn, ra, fused_skip,
                                                         label_alias, nlabels,
                                                         tlab_c, 0);
                    if (chased != tlab_c) {
                        size_t k = ncbr + 1;
                        while (k < fn->insts.len
                               && fn->insts.data[k].op == IR_DBG_VALUE)
                            k++;
                        while (k < fn->insts.len) {
                            IROpcode op = fn->insts.data[k].op;
                            if (op == IR_DBG_VALUE || op == IR_COPY) { k++; continue; }
                            if (op == IR_BR) { k++; continue; }
                            break;
                        }
                        if (k < fn->insts.len
                            && fn->insts.data[k].op == IR_LABEL
                            && (int)fn->insts.data[k].imm == flab_c) {
                            {
                                size_t _at = ncbr;
                                if (fused_skip) {
                                    for (size_t _i = _at; _i < k; _i++)
                                        fused_skip[_i] = 1;
                                }
                            }
                            tlab_c = chased;
                            true_fall = 0;
                            false_fall = 1;
                        }
                    }
                } else {
                    tlab_c = chase_identity_br_label(fn, ra, fused_skip,
                                                     label_alias, nlabels,
                                                     tlab_c, 0);
                    flab_c = chase_identity_br_label(fn, ra, fused_skip,
                                                     label_alias, nlabels,
                                                     flab_c, 0);
                }
                int true_back = (tlab_c >= 0 && tlab_c < nlabels
                                 && label_off[tlab_c] != (size_t)-1);
                int false_back = (flab_c >= 0 && flab_c < nlabels
                                  && label_off[flab_c] != (size_t)-1);
                int keep = (x87.depth > 0);
                int true_hdr = (tlab_c >= 0 && tlab_c < nlabels
                                && x87_loop_hdr && x87_loop_hdr[tlab_c]);

                if (keep && true_fall && true_hdr && !false_back) {
                    /* Header entry: fall through with live stack; exit via
                     * out-of-line flush stub to false. */
                    size_t p1 = emit_jcc_rel32(&out->text, (uint8_t)(cc ^ 1));
                    size_t a1 = out->text.len;
                    if (nx87_stubs >= cap_x87_stubs) {
                        cap_x87_stubs = cap_x87_stubs ? cap_x87_stubs * 2 : 4;
                        x87_stubs = xrealloc(x87_stubs,
                                             (size_t)cap_x87_stubs * sizeof(*x87_stubs));
                    }
                    x87_stubs[nx87_stubs].patch_at = p1;
                    x87_stubs[nx87_stubs].after = a1;
                    x87_stubs[nx87_stubs].target_lab = flab_c;
                    x87_stubs[nx87_stubs].st = x87;
                    nx87_stubs++;
                } else if (keep && false_fall && true_back && true_hdr) {
                    /* Latch: jcc keep to header; flush then fall to exit. */
                    if (!emit_jcc_short_to(&out->text, cc, label_off[tlab_c])) {
                        size_t p1 = emit_jcc_rel32(&out->text, cc);
                        size_t a1 = out->text.len;
                        ADD_PATCH(p1, tlab_c, a1);
                    }
                    x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                } else if (keep && true_back && true_hdr && !false_back && !true_fall && !false_fall) {
                    if (!emit_jcc_short_to(&out->text, cc, label_off[tlab_c])) {
                        size_t p1 = emit_jcc_rel32(&out->text, cc);
                        size_t a1 = out->text.len;
                        ADD_PATCH(p1, tlab_c, a1);
                    }
                    x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    if (!(flab_c >= 0 && flab_c < nlabels
                          && label_off[flab_c] != (size_t)-1
                          && emit_jmp_short_to(&out->text, label_off[flab_c]))) {
                        size_t p2 = emit_jmp_rel32(&out->text);
                        size_t a2 = out->text.len;
                        ADD_PATCH(p2, flab_c, a2);
                    }
                } else if (keep && false_back && !true_back && !true_fall && !false_fall
                           && flab_c >= 0 && flab_c < nlabels
                           && x87_loop_hdr && x87_loop_hdr[flab_c]) {
                    if (!emit_jcc_short_to(&out->text, (uint8_t)(cc ^ 1),
                                           label_off[flab_c])) {
                        size_t p1 = emit_jcc_rel32(&out->text, (uint8_t)(cc ^ 1));
                        size_t a1 = out->text.len;
                        ADD_PATCH(p1, flab_c, a1);
                    }
                    x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    if (!(tlab_c >= 0 && tlab_c < nlabels
                          && label_off[tlab_c] != (size_t)-1
                          && emit_jmp_short_to(&out->text, label_off[tlab_c]))) {
                        size_t p2 = emit_jmp_rel32(&out->text);
                        size_t a2 = out->text.len;
                        ADD_PATCH(p2, tlab_c, a2);
                    }
                } else {
                    if (x87.depth > 0)
                        x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    if (true_fall) {
                        int tlab = flab_c;
                        if (tlab >= 0 && tlab < nlabels
                            && label_off[tlab] != (size_t)-1
                            && emit_jcc_short_to(&out->text, (uint8_t)(cc ^ 1),
                                                 label_off[tlab]))
                            break;
                        size_t p1 = emit_jcc_rel32(&out->text, (uint8_t)(cc ^ 1));
                        size_t a1 = out->text.len;
                        ADD_PATCH(p1, flab_c, a1);
                    } else if (false_fall) {
                        int tlab = tlab_c;
                        if (tlab >= 0 && tlab < nlabels
                            && label_off[tlab] != (size_t)-1
                            && emit_jcc_short_to(&out->text, cc, label_off[tlab]))
                            break;
                        size_t p1 = emit_jcc_rel32(&out->text, cc);
                        size_t a1 = out->text.len;
                        ADD_PATCH(p1, tlab_c, a1);
                    } else {
                        int tlab = tlab_c;
                        if (!(tlab >= 0 && tlab < nlabels
                              && label_off[tlab] != (size_t)-1
                              && emit_jcc_short_to(&out->text, cc,
                                                   label_off[tlab]))) {
                            size_t p1 = emit_jcc_rel32(&out->text, cc);
                            size_t a1 = out->text.len;
                            ADD_PATCH(p1, tlab_c, a1);
                        }
                        int flab = flab_c;
                        if (flab >= 0 && flab < nlabels
                            && label_off[flab] != (size_t)-1
                            && emit_jmp_short_to(&out->text, label_off[flab]))
                            break;
                        size_t p2 = emit_jmp_rel32(&out->text);
                        size_t a2 = out->text.len;
                        ADD_PATCH(p2, flab_c, a2);
                    }
                }
                break;
            }

            case IR_PARAM:
                /* Already handled during prologue (push-then-pop dance).
                 * Skip here.  */
                break;

            case IR_CALL: {
                trunc_fwd_v = -1;
                x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                /* Arm64 memory barrier.  x86 uses lock orq $0,(%rsp)
                 * like gcc -O1 for __sync_synchronize (full barrier). */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_dmb") == 0) {
                    emit_lock_or0_rsp(&out->text);
                    break;
                }
                /* Arm64 uses SWP.  x86 keeps a plain swap of the same width. */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_swp") == 0
                    && inst->call_nargs >= 2) {
                    int w = inst->width;
                    if (w != 1 && w != 2 && w != 4 && w != 8) w = 4;
                    int fp = (w == 4 || w == 8) && inst->call_args[1] >= 0
                             && value_is_float_class(fn, inst->call_args[1]) == 1;
                    if (fp) {
                        ensure_reg(&out->text, inst->call_args[0], REG_RCX, ra);
                        emit_push_r(&out->text, REG_RCX);
                        ensure_reg_xmm(&out->text, inst->call_args[1], 0,
                                       ra_xmm, gp_spill_area);
                        if (w == 8) emit_movq_gp_xmm(&out->text, REG_RDX, 0);
                        else emit_movd_gp_xmm(&out->text, REG_RDX, 0);
                        emit_pop_r(&out->text, REG_RCX);
                        emit_load_via_ptr(&out->text, REG_RAX, REG_RCX, w, 1);
                        emit_store_via_ptr(&out->text, REG_RCX, REG_RDX, w);
                        if (w == 8) emit_movq_xmm_gp(&out->text, 0, REG_RAX);
                        else emit_movd_xmm_gp(&out->text, 0, REG_RAX);
                        if (inst->dst >= 0 && value_is_float_class(fn, inst->dst) == 1) {
                            int nbytes = w;
                            if (dr >= 0 && dr != 0)
                                emit_xmm_copy(&out->text, dr, 0, nbytes);
                            else if (dr < 0)
                                spill_if_needed_xmm(&out->text, inst->dst, 0,
                                                    ra_xmm, gp_spill_area);
                        }
                        break;
                    }
                    ensure_reg(&out->text, inst->call_args[0], REG_RCX, ra);
                    emit_push_r(&out->text, REG_RCX);
                    ensure_reg(&out->text, inst->call_args[1], REG_RAX, ra);
                    emit_push_r(&out->text, REG_RAX);
                    emit_pop_r(&out->text, REG_RDX);
                    emit_pop_r(&out->text, REG_RCX);
                    emit_load_via_ptr(&out->text, REG_RAX, REG_RCX, w, inst->is_unsigned);
                    emit_store_via_ptr(&out->text, REG_RCX, REG_RDX, w);
                    if (inst->dst >= 0) {
                        if (dr >= 0) {
                            if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                    }
                    break;
                }
                /* Arm64 uses LDADD/LDCLR/….  x86 emits lock RMW like gcc -O1:
                 * xadd when the old value is used, lock and/or/xor/add when not,
                 * and a lock cmpxchg loop when a bitwise fetch needs the old. */
                if (inst->call_name && inst->call_nargs >= 2 &&
                    (strcmp(inst->call_name, "__fakecc_ldadd") == 0 ||
                     strcmp(inst->call_name, "__fakecc_ldclr") == 0 ||
                     strcmp(inst->call_name, "__fakecc_ldeor") == 0 ||
                     strcmp(inst->call_name, "__fakecc_ldset") == 0)) {
                    int w = inst->width;
                    if (w != 1 && w != 2 && w != 4 && w != 8) w = 4;
                    int is_add = strcmp(inst->call_name, "__fakecc_ldadd") == 0;
                    int is_clr = strcmp(inst->call_name, "__fakecc_ldclr") == 0;
                    int is_eor = strcmp(inst->call_name, "__fakecc_ldeor") == 0;
                    int is_set = strcmp(inst->call_name, "__fakecc_ldset") == 0;
                    uint8_t mem_op = is_clr ? 0x21 : is_eor ? 0x31
                                     : is_set ? 0x09 : 0x01;
                    int need_old = inst->dst >= 0 && raw_uses
                                   && inst->dst < nvals_f
                                   && raw_uses[inst->dst] > 0;
                    int ptr_home = gp_home(ra, inst->call_args[0]);
                    int val_home = gp_home(ra, inst->call_args[1]);
                    int rip_sym = -1;
                    if (g_codegen_o1_mode) {
                        const char *gn = peel_gaddr_name_unique(
                            fn, ssa_def, inst->call_args[0]);
                        if (gn && gaddr_is_local_abs(ir, gn)) {
                            rip_sym = emit_module_find_symbol(out, gn);
                            if (rip_sym < 0
                                || out->syms[rip_sym].shndx == SECT_UNDEF)
                                rip_sym = -1;
                        }
                    }
                    if (!need_old) {
                        /* lock and/or/xor/add %val, mem — old unused. */
                        int vr = val_home;
                        if (vr < 0 || vr == REG_RSP
                            || (rip_sym < 0 && ptr_home >= 0 && vr == ptr_home)) {
                            vr = pick_gp_scratch(ra, ptr_home, REG_RSP, -1);
                            if (ptr_home >= 0 && vr == ptr_home)
                                vr = (ptr_home == REG_RAX) ? REG_RCX : REG_RAX;
                            ensure_reg(&out->text, inst->call_args[1], vr, ra);
                        }
                        if (rip_sym >= 0) {
                            size_t patch = emit_lock_arith_r_rip(
                                &out->text, mem_op, vr, w);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                  rip_sym, -4);
                        } else {
                            int ptr_r = ptr_home;
                            if (ptr_r < 0 || ptr_r == REG_RSP || ptr_r == vr) {
                                ptr_r = pick_gp_scratch(ra, vr, REG_RSP, -1);
                                if (ptr_r == vr)
                                    ptr_r = (vr == REG_RCX) ? REG_RDX : REG_RCX;
                                ensure_reg(&out->text, inst->call_args[0],
                                           ptr_r, ra);
                            }
                            emit_lock_arith_r_via_ptr(&out->text, mem_op, ptr_r,
                                                      vr, w);
                        }
                    } else if (is_add) {
                        /* lock xadd %ar, mem — ar receives the previous value.
                         * Prefers the delta home when the pre-pass coalesced
                         * dest onto a dying delta (no copy before xadd). */
                        int ar = (dr >= 0 && dr != REG_RSP) ? dr : REG_RAX;
                        if (rip_sym < 0 && ptr_home >= 0 && ar == ptr_home)
                            ar = REG_RAX;
                        if (rip_sym < 0 && ptr_home >= 0 && ar == ptr_home)
                            ar = REG_RDX;
                        if (val_home != ar)
                            ensure_reg(&out->text, inst->call_args[1], ar, ra);
                        if (rip_sym >= 0) {
                            size_t patch = emit_lock_xadd_rip(&out->text, ar, w);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                  rip_sym, -4);
                        } else {
                            int ptr_r = ptr_home;
                            if (ptr_r < 0 || ptr_r == REG_RSP || ptr_r == ar) {
                                ptr_r = pick_gp_scratch(ra, ar, REG_RSP, -1);
                                if (ptr_r == ar)
                                    ptr_r = (ar == REG_RCX) ? REG_RDX : REG_RCX;
                                ensure_reg(&out->text, inst->call_args[0],
                                           ptr_r, ra);
                            }
                            emit_lock_xadd_via_ptr(&out->text, ar, ptr_r, w);
                        }
                        if (dr >= 0) {
                            if (dr != ar) emit_mov_rr(&out->text, dr, ar);
                        } else {
                            spill_if_needed(&out->text, inst->dst, ar, ra);
                        }
                        /* Sole-use old into ADD(acc, old): emit mov+add into
                         * the ADD dest (avoids addr32 lea whose 0x67 temp is
                         * smashed the same way as LOCK under self-host). */
                        if (g_codegen_o1_mode && inst->dst >= 0
                            && raw_uses && inst->dst < nvals_f
                            && raw_uses[inst->dst] == 1 && ar >= 0) {
                            for (size_t uj = j + 1; uj < fn->insts.len
                                 && uj < j + 8; uj++) {
                                if (skip_body[uj] || fused_skip[uj]) continue;
                                const IRInst *ad = &fn->insts.data[uj];
                                if (ad->op != IR_ADD || ad->is_float) break;
                                if (ad->a != inst->dst && ad->b != inst->dst)
                                    break;
                                IRValue acc = (ad->a == inst->dst) ? ad->b
                                                                   : ad->a;
                                int acc_h = gp_home(ra, acc);
                                int add_dr = gp_home(ra, ad->dst);
                                int aw = ad->width > 0 ? ad->width : w;
                                if (aw != 4 && aw != 8) aw = 4;
                                if (acc_h < 0 || add_dr < 0
                                    || acc_h == REG_RSP || add_dr == REG_RSP)
                                    break;
                                if (add_dr != ar) {
                                    if (add_dr != acc_h)
                                        emit_mov_rr(&out->text, add_dr, acc_h);
                                    if (add_dr != ar)
                                        emit_arith_rr_w(&out->text, 0x01,
                                                        add_dr, ar, aw);
                                } else if (acc_h != ar) {
                                    emit_arith_rr_w(&out->text, 0x01, ar,
                                                    acc_h, aw);
                                    if (add_dr != ar)
                                        emit_mov_rr(&out->text, add_dr, ar);
                                }
                                fused_skip[uj] = 1;
                                break;
                            }
                        }
                    } else {
                        /* Bitwise fetch with used old: lock cmpxchg loop. */
                        int vr = val_home;
                        if (vr < 0 || vr == REG_RSP || vr == REG_RAX
                            || (rip_sym < 0 && ptr_home >= 0 && vr == ptr_home)) {
                            vr = pick_gp_scratch(ra, ptr_home, REG_RAX, REG_RSP);
                            ensure_reg(&out->text, inst->call_args[1], vr, ra);
                        }
                        int ptr_r = -1;
                        if (rip_sym < 0) {
                            ptr_r = ptr_home;
                            if (ptr_r < 0 || ptr_r == REG_RSP || ptr_r == REG_RAX
                                || ptr_r == vr) {
                                ptr_r = pick_gp_scratch(ra, vr, REG_RAX, REG_RSP);
                                if (ptr_r == vr || ptr_r == REG_RAX)
                                    ptr_r = REG_RDX;
                                if (ptr_r == vr || ptr_r == REG_RAX)
                                    ptr_r = REG_RCX;
                                ensure_reg(&out->text, inst->call_args[0],
                                           ptr_r, ra);
                            }
                        }
                        int neu = pick_gp_scratch(ra, ptr_r, vr, REG_RAX);
                        size_t loop = out->text.len;
                        if (rip_sym >= 0) {
                            size_t lp = emit_load_rip_w(&out->text, REG_RAX, w, 1);
                            emit_module_add_reloc(out, lp, R_X86_64_PC32,
                                                  rip_sym, -4);
                        } else {
                            emit_load_via_ptr(&out->text, REG_RAX, ptr_r, w, 1);
                        }
                        emit_mov_rr(&out->text, neu, REG_RAX);
                        emit_arith_rr_w(&out->text, mem_op, neu, vr,
                                        w >= 4 ? w : 4);
                        if (rip_sym >= 0) {
                            size_t patch = emit_lock_cmpxchg_rip(
                                &out->text, neu, w);
                            emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                                  rip_sym, -4);
                        } else {
                            emit_lock_cmpxchg_via_ptr(&out->text, neu, ptr_r, w);
                        }
                        size_t jne = emit_jcc_rel32(&out->text, 0x85);
                        patch_rel32(&out->text, jne, loop);
                        if (dr >= 0) {
                            if (dr != REG_RAX)
                                emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                    }
                    break;
                }

                /* Float add/sub retries with CAS on arm64.  x86 does one
                 * plain load, add, and store so a single thread matches. */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_fadd") == 0
                    && inst->call_nargs >= 2) {
                    int w = inst->width;
                    if (w != 4 && w != 8) w = 4;
                    int sub = (inst->imm & 4) != 0;
                    int ret_new = (inst->imm & 8) != 0;
                    ensure_reg(&out->text, inst->call_args[0], REG_RCX, ra);
                    emit_push_r(&out->text, REG_RCX);
                    ensure_reg_xmm(&out->text, inst->call_args[1], 1,
                                   ra_xmm, gp_spill_area);
                    emit_pop_r(&out->text, REG_RCX);
                    emit_load_via_ptr(&out->text, REG_RAX, REG_RCX, w, 1);
                    emit_mov_rr(&out->text, REG_RDX, REG_RAX);
                    if (w == 8) emit_movq_xmm_gp(&out->text, 0, REG_RAX);
                    else emit_movd_xmm_gp(&out->text, 0, REG_RAX);
                    emit_sse_arith(&out->text, sub ? 0x5C : 0x58, 0, 1, w == 4);
                    if (w == 8) emit_movq_gp_xmm(&out->text, REG_RAX, 0);
                    else emit_movd_gp_xmm(&out->text, REG_RAX, 0);
                    emit_store_via_ptr(&out->text, REG_RCX, REG_RAX, w);
                    if (!ret_new) emit_mov_rr(&out->text, REG_RAX, REG_RDX);
                    if (w == 8) emit_movq_xmm_gp(&out->text, 0, REG_RAX);
                    else emit_movd_xmm_gp(&out->text, 0, REG_RAX);
                    if (inst->dst >= 0 && value_is_float_class(fn, inst->dst) == 1) {
                        if (dr >= 0 && dr != 0)
                            emit_xmm_copy(&out->text, dr, 0, w);
                        else if (dr < 0)
                            spill_if_needed_xmm(&out->text, inst->dst, 0,
                                                ra_xmm, gp_spill_area);
                    }
                    break;
                }
                /* Arm64 uses CAS.  x86: lock cmpxchg; on failure store the
                 * observed value through exp_ptr; return 0/1. */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_cas") == 0
                    && inst->call_nargs >= 3) {
                    int w = inst->width;
                    if (w != 1 && w != 2 && w != 4 && w != 8) w = 4;
                    int ptr_home = gp_home(ra, inst->call_args[0]);
                    int exp_home = gp_home(ra, inst->call_args[1]);
                    int des_home = -1;
                    int des_r;
                    int fp_des = (w == 4 || w == 8) && inst->call_args[2] >= 0
                                 && value_is_float_class(fn, inst->call_args[2]) == 1;
                    if (!fp_des)
                        des_home = gp_home(ra, inst->call_args[2]);
                    des_r = (des_home >= 0 && des_home != REG_RSP
                             && des_home != REG_RAX) ? des_home : -1;
                    int ptr_r = (ptr_home >= 0 && ptr_home != REG_RSP
                                 && ptr_home != REG_RAX) ? ptr_home : -1;
                    int exp_r = (exp_home >= 0 && exp_home != REG_RSP
                                 && exp_home != REG_RAX) ? exp_home : -1;
                    if (des_r < 0)
                        des_r = pick_gp_scratch(ra, ptr_r, exp_r, REG_RAX);
                    if (ptr_r < 0 || ptr_r == des_r) {
                        ptr_r = pick_gp_scratch(ra, des_r, exp_r, REG_RAX);
                        if (ptr_r == des_r)
                            ptr_r = (des_r == REG_RCX) ? REG_RDX : REG_RCX;
                    }
                    if (exp_r < 0 || exp_r == des_r || exp_r == ptr_r) {
                        exp_r = pick_gp_scratch(ra, des_r, ptr_r, REG_RAX);
                        if (exp_r == des_r || exp_r == ptr_r)
                            exp_r = REG_R8;
                        if (exp_r == des_r || exp_r == ptr_r)
                            exp_r = REG_R9;
                    }
                    if (ptr_home != ptr_r)
                        ensure_reg(&out->text, inst->call_args[0], ptr_r, ra);
                    if (exp_home != exp_r)
                        ensure_reg(&out->text, inst->call_args[1], exp_r, ra);
                    if (fp_des) {
                        ensure_reg_xmm(&out->text, inst->call_args[2], 0,
                                       ra_xmm, gp_spill_area);
                        if (w == 8) emit_movq_gp_xmm(&out->text, des_r, 0);
                        else emit_movd_gp_xmm(&out->text, des_r, 0);
                    } else if (des_home != des_r) {
                        ensure_reg(&out->text, inst->call_args[2], des_r, ra);
                    }
                    emit_load_via_ptr(&out->text, REG_RAX, exp_r, w, 1);
                    emit_lock_cmpxchg_via_ptr(&out->text, des_r, ptr_r, w);
                    size_t je = emit_jcc_rel32(&out->text, 0x84);
                    emit_store_via_ptr(&out->text, exp_r, REG_RAX, w);
                    emit_xor_rr(&out->text, REG_RAX);
                    size_t jmp = emit_jmp_rel32(&out->text);
                    patch_rel32(&out->text, je, out->text.len);
                    emit_mov_imm(&out->text, REG_RAX, 1);
                    patch_rel32(&out->text, jmp, out->text.len);
                    rax_holder = -1;
                    g_rax_holder = -1;
                    if (inst->dst >= 0) {
                        if (dr >= 0) {
                            if (dr != REG_RAX)
                                emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                    }
                    break;
                }

                /* Expected is a value; result is ZF from lock cmpxchg as 0/1.
                 * xor the flag home before cmpxchg so sete alone yields a
                 * zero-extended boolean without clobbering ZF afterwards. */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_cas_bool") == 0
                    && inst->call_nargs >= 3) {
                    int w = inst->width;
                    if (w != 1 && w != 2 && w != 4 && w != 8) w = 4;
                    int ptr_home = gp_home(ra, inst->call_args[0]);
                    int exp_home = gp_home(ra, inst->call_args[1]);
                    int des_home = gp_home(ra, inst->call_args[2]);
                    int rip_sym = -1;
                    if (g_codegen_o1_mode) {
                        const char *gn = peel_gaddr_name_unique(
                            fn, ssa_def, inst->call_args[0]);
                        if (gn && gaddr_is_local_abs(ir, gn)) {
                            rip_sym = emit_module_find_symbol(out, gn);
                            if (rip_sym < 0
                                || out->syms[rip_sym].shndx == SECT_UNDEF)
                                rip_sym = -1;
                        }
                    }
                    int des_r = (des_home >= 0 && des_home != REG_RSP
                                 && des_home != REG_RAX) ? des_home : -1;
                    int ptr_r = -1;
                    if (rip_sym < 0) {
                        ptr_r = (ptr_home >= 0 && ptr_home != REG_RSP
                                 && ptr_home != REG_RAX) ? ptr_home : -1;
                    }
                    if (des_r < 0)
                        des_r = pick_gp_scratch(ra, ptr_r, REG_RAX, REG_RSP);
                    if (rip_sym < 0 && (ptr_r < 0 || ptr_r == des_r)) {
                        ptr_r = pick_gp_scratch(ra, des_r, REG_RAX, REG_RSP);
                        if (ptr_r == des_r)
                            ptr_r = (des_r == REG_RCX) ? REG_RDX : REG_RCX;
                    }
                    int flag_r = (dr >= 0 && dr != REG_RSP && dr != REG_RAX
                                  && dr != ptr_r && dr != des_r) ? dr : -1;
                    if (flag_r < 0) {
                        flag_r = pick_gp_scratch(ra, ptr_r, des_r, REG_RAX);
                        if (flag_r == ptr_r || flag_r == des_r || flag_r == REG_RAX)
                            flag_r = REG_RDX;
                        if (flag_r == ptr_r || flag_r == des_r || flag_r == REG_RAX)
                            flag_r = REG_RCX;
                        if (flag_r == ptr_r || flag_r == des_r || flag_r == REG_RAX)
                            flag_r = REG_R8;
                    }
                    if (rip_sym < 0 && ptr_home != ptr_r)
                        ensure_reg(&out->text, inst->call_args[0], ptr_r, ra);
                    if (des_home != des_r)
                        ensure_reg(&out->text, inst->call_args[2], des_r, ra);
                    /* Expected must land in RAX before sete.  flag_r may be
                     * expected's former home (sync's cur in rsi). */
                    if (exp_home != REG_RAX)
                        ensure_reg(&out->text, inst->call_args[1], REG_RAX, ra);
                    /* Skip clear-xor when the only user is BXOR into another
                     * GP home: isel emits xor %flag_l, %other_l (byte). */
                    {
                        int skip_clear = 0;
                        if (g_codegen_o1_mode && inst->dst >= 0
                            && inst->dst < nvals_f && raw_uses
                            && raw_uses[inst->dst] == 1) {
                            for (size_t uj = 0; uj < fn->insts.len; uj++) {
                                if (skip_body[uj] || fused_skip[uj]) continue;
                                const IRInst *u = &fn->insts.data[uj];
                                int hit = 0;
                                if (u->op != IR_ADDR && u->a == inst->dst)
                                    hit = 1;
                                if (u->op != IR_CBR && u->op != IR_CALL
                                    && u->op != IR_ASM && u->b == inst->dst)
                                    hit = 1;
                                if ((u->op == IR_RETURN || u->op == IR_SELECT)
                                    && u->c == inst->dst)
                                    hit = 1;
                                if (u->op == IR_CALL && u->call_args) {
                                    for (int k = 0; k < u->call_nargs; k++)
                                        if (u->call_args[k] == inst->dst)
                                            hit = 1;
                                }
                                if (!hit) continue;
                                if (u->op == IR_BXOR && !u->is_float
                                    && (u->a == inst->dst || u->b == inst->dst))
                                    skip_clear = 1;
                                break;
                            }
                        }
                        if (!skip_clear)
                            emit_xor_rr(&out->text, flag_r);
                    }
                    if (rip_sym >= 0) {
                        size_t patch = emit_lock_cmpxchg_rip(&out->text, des_r, w);
                        emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                              rip_sym, -4);
                    } else {
                        emit_lock_cmpxchg_via_ptr(&out->text, des_r, ptr_r, w);
                    }
                    emit_setcc_r(&out->text, 0x94 /* sete */, flag_r);
                    /* cmpxchg clobbered RAX (old mem); expected is dead. */
                    rax_holder = -1;
                    g_rax_holder = -1;
                    if (inst->dst >= 0) {
                        if (dr >= 0) {
                            if (dr != flag_r)
                                emit_mov_rr(&out->text, dr, flag_r);
                        } else {
                            spill_if_needed(&out->text, inst->dst, flag_r, ra);
                        }
                    }
                    break;
                }

                /* Expected is a value.  lock cmpxchg leaves the previous
                 * memory contents in RAX (success or failure). */
                if (inst->call_name && strcmp(inst->call_name, "__fakecc_cas_old") == 0
                    && inst->call_nargs >= 3) {
                    int w = inst->width;
                    if (w != 1 && w != 2 && w != 4 && w != 8) w = 4;
                    int ptr_home = gp_home(ra, inst->call_args[0]);
                    int exp_home = gp_home(ra, inst->call_args[1]);
                    int des_home = gp_home(ra, inst->call_args[2]);
                    int rip_sym = -1;
                    if (g_codegen_o1_mode) {
                        const char *gn = peel_gaddr_name_unique(
                            fn, ssa_def, inst->call_args[0]);
                        if (gn && gaddr_is_local_abs(ir, gn)) {
                            rip_sym = emit_module_find_symbol(out, gn);
                            if (rip_sym < 0
                                || out->syms[rip_sym].shndx == SECT_UNDEF)
                                rip_sym = -1;
                        }
                    }
                    int des_r = (des_home >= 0 && des_home != REG_RSP
                                 && des_home != REG_RAX) ? des_home : -1;
                    int ptr_r = -1;
                    if (rip_sym < 0) {
                        ptr_r = (ptr_home >= 0 && ptr_home != REG_RSP
                                 && ptr_home != REG_RAX) ? ptr_home : -1;
                    }
                    if (des_r < 0)
                        des_r = pick_gp_scratch(ra, ptr_r, REG_RAX, REG_RSP);
                    if (rip_sym < 0 && (ptr_r < 0 || ptr_r == des_r)) {
                        ptr_r = pick_gp_scratch(ra, des_r, REG_RAX, REG_RSP);
                        if (ptr_r == des_r)
                            ptr_r = (des_r == REG_RCX) ? REG_RDX : REG_RCX;
                    }
                    /* Move ptr/desired before overwriting RAX with expected. */
                    if (rip_sym < 0 && ptr_home != ptr_r)
                        ensure_reg(&out->text, inst->call_args[0], ptr_r, ra);
                    if (des_home != des_r)
                        ensure_reg(&out->text, inst->call_args[2], des_r, ra);
                    if (exp_home != REG_RAX)
                        ensure_reg(&out->text, inst->call_args[1], REG_RAX, ra);
                    if (rip_sym >= 0) {
                        size_t patch = emit_lock_cmpxchg_rip(&out->text, des_r, w);
                        emit_module_add_reloc(out, patch, R_X86_64_PC32,
                                              rip_sym, -4);
                    } else {
                        emit_lock_cmpxchg_via_ptr(&out->text, des_r, ptr_r, w);
                    }
                    if (inst->dst >= 0 && inst->dst < nvals_f
                        && cas_old_rax[inst->dst]) {
                        /* Result already in RAX; keep it for the dying use. */
                        rax_holder = inst->dst;
                        g_rax_holder = rax_holder;
                    } else {
                        rax_holder = -1;
                        g_rax_holder = -1;
                        if (inst->dst >= 0) {
                            if (dr >= 0) {
                                if (dr != REG_RAX)
                                    emit_mov_rr(&out->text, dr, REG_RAX);
                            } else {
                                spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                            }
                        }
                    }
                    break;
                }
                /* __syscall(num, a0..a5) — emit a raw `syscall` instruction.
                 * Linux x86-64 syscall ABI: rax = num, args in rdi/rsi/rdx/r10/r8/r9.
                 * We use the same push-then-pop dance to load args safely. */
                if (inst->call_name && strcmp(inst->call_name, "__syscall") == 0) {
                    static const int SYS_ARG_REGS[7] = {
                        REG_RAX, REG_RDI, REG_RSI, REG_RDX,
                        REG_R10, REG_R8, REG_R9
                    };
                    int nargs = inst->call_nargs;
                    /* Push args in reverse order */
                    for (int k = 0; k < nargs; k++) {
                        ensure_reg(&out->text, inst->call_args[k], REG_RCX, ra);
                        emit_push_r(&out->text, REG_RCX);
                    }
                    /* Pop into syscall arg regs in reverse (arg 0 = num → RAX) */
                    for (int k = nargs - 1; k >= 0; k--) {
                        emit_pop_r(&out->text, SYS_ARG_REGS[k]);
                    }
                    if (target_current()->os == TOS_WINDOWS) {
                        /* Linux `syscall` is not the Windows ABI.  The PE
                         * linker defines __fakecc_win_syscall, which reads
                         * these same registers and calls kernel32. */
                        size_t patch = emit_call_rel32(&out->text);
                        int esym = emit_module_find_symbol(out, "__fakecc_win_syscall");
                        if (esym < 0)
                            esym = emit_module_add_undefined(out, "__fakecc_win_syscall");
                        emit_module_add_reloc(out, patch, R_X86_64_PLT32, esym, -4);
                    } else {
                        /* Emit `syscall` — 0F 05 */
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0x05);
                    }
                    /* Result in RAX; move to dst or spill. */
                    if (inst->dst >= 0 && inst->dst < nvals_f
                        && call_store_off[inst->dst] != 0) {
                        int sw = call_store_w[inst->dst] > 0
                                 ? call_store_w[inst->dst] : 8;
                        emit_store_disp(&out->text, REG_RBP, REG_RAX,
                                        call_store_off[inst->dst], sw);
                    } else if (dr >= 0) {
                        if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                    } else {
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    }
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__clone") == 0) {
                    if (target_current()->os == TOS_WINDOWS) {
                        /* No clone(2).  pthread_create on this target fails
                         * before it would emit this, but a direct call must
                         * not issue a Linux syscall either. */
                        emit_mov_imm32(&out->text, REG_RAX, -1);
                        if (dr >= 0) {
                            if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                        break;
                    }
                    static const int CLONE_ARG_REGS[6] = {
                        REG_RDI, /* fn */
                        REG_RSI, /* child_stack */
                        REG_RDX, /* flags */
                        REG_RCX, /* arg */
                        REG_R8,  /* tcb */
                        REG_R9   /* ctid */
                    };
                    int nargs = inst->call_nargs;
                    for (int k = 0; k < nargs && k < 6; k++) {
                        ensure_reg(&out->text, inst->call_args[k], REG_RCX, ra);
                        emit_push_r(&out->text, REG_RCX);
                    }
                    for (int k = (nargs < 6 ? nargs : 6) - 1; k >= 0; k--) {
                        emit_pop_r(&out->text, CLONE_ARG_REGS[k]);
                    }

                    /* 1. and $-16, %rsi */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x83);
                    emit_byte(&out->text, 0xe6); emit_byte(&out->text, 0xf0);

                    /* 2. sub $16, %rsi */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x83);
                    emit_byte(&out->text, 0xee); emit_byte(&out->text, 0x10);

                    /* 3. mov %rcx, (%rsi) -- save arg */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0x0e);

                    /* 4. mov %rdi, 8(%rsi) -- save fn */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0x7e); emit_byte(&out->text, 0x08);

                    /* 5. mov %rdx, %rdi -- flags to %rdi */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xd7);

                    /* 6. mov %r9, %rdx -- parent_tidptr = ctid */
                    emit_byte(&out->text, 0x4c); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xca);

                    /* 7. mov %r9, %r10 -- child_tidptr = ctid */
                    emit_byte(&out->text, 0x4d); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xca);

                    /* 8. mov $56, %eax -- sys_clone */
                    emit_byte(&out->text, 0xb8);
                    emit_byte(&out->text, 0x38); emit_byte(&out->text, 0x00);
                    emit_byte(&out->text, 0x00); emit_byte(&out->text, 0x00);

                    /* 9. syscall */
                    emit_byte(&out->text, 0x0f); emit_byte(&out->text, 0x05);

                    /* 10. test %rax, %rax */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x85);
                    emit_byte(&out->text, 0xc0);

                    /* 11. jnz +15 (jump over child trampoline) */
                    emit_byte(&out->text, 0x75); emit_byte(&out->text, 0x0f);

                    /* --- Child trampoline (15 bytes) --- */
                    /* pop %rdi (arg) */
                    emit_byte(&out->text, 0x5f);
                    /* pop %rax (fn) */
                    emit_byte(&out->text, 0x58);
                    /* call *%rax */
                    emit_byte(&out->text, 0xff); emit_byte(&out->text, 0xd0);
                    /* mov %rax, %rdi (exit code) */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x89);
                    emit_byte(&out->text, 0xc7);
                    /* mov $60, %eax (sys_exit) */
                    emit_byte(&out->text, 0xb8);
                    emit_byte(&out->text, 0x3c); emit_byte(&out->text, 0x00);
                    emit_byte(&out->text, 0x00); emit_byte(&out->text, 0x00);
                    /* syscall */
                    emit_byte(&out->text, 0x0f); emit_byte(&out->text, 0x05);
                    /* hlt */
                    emit_byte(&out->text, 0xf4);

                    /* --- Parent continuation --- */
                    if (dr >= 0) {
                        if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                    } else {
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    }
                    break;
                }
                /* GCC integer bit builtins: keep the full name so codegen
                 * can emit lzcnt/tzcnt/popcnt/bswap instead of a libc call. */
                if (inst->call_name && strncmp(inst->call_name, "__builtin_", 10) == 0
                    && (strstr(inst->call_name, "clz") || strstr(inst->call_name, "ctz")
                        || strstr(inst->call_name, "ffs") || strstr(inst->call_name, "popcount")
                        || strstr(inst->call_name, "parity") || strstr(inst->call_name, "clrsb")
                        || strstr(inst->call_name, "bswap"))
                    /* These all read call_args[0]; `__builtin_clz()` with no
                     * argument would be a NULL dereference.  Such a call falls
                     * through to the generic path and fails at link time. */
                    && inst->call_args && inst->call_nargs > 0) {
                    const char *bn = inst->call_name;
                    int w64 = 1;
                    if (strstr(bn, "bswap16")) w64 = 0;
                    else if (strstr(bn, "bswap32")) w64 = 0;
                    else if (strstr(bn, "bswap64")) w64 = 1;
                    else {
                        size_t L = strlen(bn);
                        if (!(L >= 2 && bn[L-2] == 'l' && bn[L-1] == 'l')
                            && !(L >= 1 && bn[L-1] == 'l'))
                            w64 = 0; /* 32-bit int variants */
                    }
                    ensure_reg(&out->text, inst->call_args[0], REG_RCX, ra);
                    if (!w64 && !strstr(bn, "bswap16")) {
                        /* 32-bit operand: zero-extend so high bits cannot affect lzcnt/tzcnt. */
                        emit_rex_wrb(&out->text, 0, REG_RCX, REG_RCX);
                        emit_byte(&out->text, 0x89);
                        emit_modrm(&out->text, 3, REG_RCX & 7, REG_RCX & 7);
                    }
                    if (strstr(bn, "bswap")) {
                        if (strstr(bn, "16")) {
                            emit_mov_rr(&out->text, REG_RAX, REG_RCX);
                            emit_and_imm32(&out->text, REG_RAX, 0xFFFF);
                            /* rorw $8, %ax */
                            emit_byte(&out->text, 0x66);
                            emit_byte(&out->text, 0xC1);
                            emit_modrm(&out->text, 3, 1, REG_RAX);
                            emit_byte(&out->text, 8);
                        } else {
                            emit_mov_rr(&out->text, REG_RAX, REG_RCX);
                            if (w64) emit_rex_wrb(&out->text, 1, 0, REG_RAX);
                            emit_byte(&out->text, 0x0F);
                            emit_byte(&out->text, (uint8_t)(0xC8 + (REG_RAX & 7)));
                        }
                    } else if (strstr(bn, "clrsb")) {
                        emit_mov_rr(&out->text, REG_R11, REG_RCX);
                        emit_mov_imm(&out->text, REG_RCX, w64 ? 63 : 31);
                        emit_mov_rr(&out->text, REG_RAX, REG_R11);
                        emit_rex_wrb(&out->text, w64, 0, REG_RAX);
                        emit_byte(&out->text, 0xD3);
                        emit_modrm(&out->text, 3, 7, REG_RAX & 7);
                        emit_bitxor_rr(&out->text, REG_RAX, REG_R11);
                        emit_byte(&out->text, 0xF3);
                        emit_rex_wrb(&out->text, w64, REG_RAX, REG_RAX);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0xBD);
                        emit_modrm(&out->text, 3, REG_RAX & 7, REG_RAX & 7);
                        emit_add_imm32(&out->text, REG_RAX, -1);
                    } else if (strstr(bn, "ffs")) {
                        emit_xor_rr(&out->text, REG_RAX);
                        emit_byte(&out->text, 0xF3);
                        emit_rex_wrb(&out->text, w64, REG_RDX, REG_RCX);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0xBC);
                        emit_modrm(&out->text, 3, REG_RDX & 7, REG_RCX & 7);
                        emit_add_imm32(&out->text, REG_RDX, 1);
                        emit_test_rr(&out->text, REG_RCX);
                        emit_rex_wrb(&out->text, 1, REG_RAX, REG_RDX);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, 0x45); /* cmovnz rax, rdx */
                        emit_modrm(&out->text, 3, REG_RAX & 7, REG_RDX & 7);
                    } else {
                        uint8_t opc = 0xBD; /* lzcnt */
                        if (strstr(bn, "ctz")) opc = 0xBC;
                        else if (strstr(bn, "popcount") || strstr(bn, "parity")) opc = 0xB8;
                        emit_byte(&out->text, 0xF3);
                        emit_rex_wrb(&out->text, w64, REG_RAX, REG_RCX);
                        emit_byte(&out->text, 0x0F);
                        emit_byte(&out->text, opc);
                        emit_modrm(&out->text, 3, REG_RAX & 7, REG_RCX & 7);
                        if (strstr(bn, "parity"))
                            emit_and_imm32(&out->text, REG_RAX, 1);
                    }
                    if (inst->dst >= 0) {
                        if (dr >= 0) {
                            if (dr != REG_RAX)
                                emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                    }
                    break;
                }
                /* __builtin_ctzll(x) — count trailing zeros of a nonzero uint64.
                 * Emit `bsf rax, src` (0F BC /r): index of least significant set
                 * bit == ctz for nonzero input.  The source guarantee (_w &&)
                 * means the input is never zero, so bsf's ZF=1/undefined-dst
                 * case never occurs.  Result lands in RAX; move it to dst's
                 * home register (mirroring the generic GP result handling). */
                if (inst->call_name
                    && strcmp(inst->call_name, "__builtin_ctzll") == 0) {
                    ensure_reg(&out->text, inst->call_args[0], REG_RCX, ra);
                    emit_rex_wrb(&out->text, 1, REG_RAX, REG_RCX);
                    emit_byte(&out->text, 0x0F);
                    emit_byte(&out->text, 0xBC);
                    emit_modrm(&out->text, 3, REG_RAX & 7, REG_RCX & 7);
                    if (inst->dst >= 0) {
                        if (dr >= 0) {
                            if (dr != REG_RAX)
                                emit_mov_rr(&out->text, dr, REG_RAX);
                        } else {
                            spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                        }
                    }
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__builtin_apply_args") == 0) {
                    emit_builtin_apply_args(&out->text, inst, ra, dr, apply_args_rbp_off);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__builtin_apply") == 0) {
                    emit_builtin_apply(&out->text, inst, ra, dr,
                                       apply_result_rbp_off, apply_saved_sp_rbp_off);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__builtin_return") == 0) {
                    emit_builtin_return(&out->text, inst, ra, prologue_stack, cs_used,
                                        fn->has_dyn_alloca, omit_fp);
                    break;
                }
                /* va_start / va_arg / va_end — variadic builtins.  They are named
                 * calls (call_name set) and operate on the va_list pointer that
                 * was passed as call_args[0].  Dispatch by name. */
                if (inst->call_name && strcmp(inst->call_name, "__fcc_va_gp_base") == 0) {
                    int target = dr >= 0 ? dr : REG_RAX;
                    emit_mov_imm32(&out->text, target, va_gp_offset);
                    if (dr < 0) spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__fcc_va_fp_base") == 0) {
                    int target = dr >= 0 ? dr : REG_RAX;
                    emit_mov_imm32(&out->text, target, va_fp_offset);
                    if (dr < 0) spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__fcc_va_ov_ptr") == 0) {
                    int target = dr >= 0 ? dr : REG_RAX;
                    emit_lea_rbp(&out->text, target, va_overflow_off);
                    if (dr < 0) spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "__fcc_va_rs_ptr") == 0) {
                    int target = dr >= 0 ? dr : REG_RAX;
                    emit_lea_rbp(&out->text, target, -frame_down);
                    if (dr < 0) spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "va_start") == 0) {
                    int ap_frame = 0;
                    if (inst->call_nargs >= 1)
                        fold_ptr_off(fn, ssa_def, alloca_off, inst->call_args[0],
                                     &ap_frame, 0);
                    emit_va_start(&out->text, inst, ra, va_gp_offset,
                                  va_fp_offset, va_overflow_off, -frame_down,
                                  ap_frame);
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "va_end") == 0) {
                    /* va_end is a no-op for our ABI. */
                    break;
                }
                if (inst->call_name && strcmp(inst->call_name, "va_arg") == 0) {
                    int ap_frame = 0;
                    if (inst->call_nargs >= 1)
                        fold_ptr_off(fn, ssa_def, alloca_off, inst->call_args[0],
                                     &ap_frame, 0);
                    emit_va_arg(&out->text, fn, inst, ra, ra_xmm, gp_spill_area,
                                ld_off, ap_frame);
                    break;
                }
                if (inst->call_name &&
                    (strcmp(inst->call_name, "unreachable") == 0 ||
                     strcmp(inst->call_name, "__builtin_unreachable") == 0 ||
                     strcmp(inst->call_name, "trap") == 0 ||
                     strcmp(inst->call_name, "__builtin_trap") == 0)) {
                    emit_byte(&out->text, 0x0F);
                    emit_byte(&out->text, 0x0B); /* ud2 */
                    break;
                }
                int nargs = inst->call_nargs;
                /* SysV AMD64 assigns the first 6 INTEGER-class args to
                 * RDI,RSI,RDX,RCX,R8,R9 and the first 8 SSE-class (float/
                 * double) args to XMM0-XMM7, the two counters independent.
                 * Args that don't fit in their class's registers are passed
                 * on the stack at [rsp+8], [rsp+16], ...  Decide each arg's
                 * target up front. */
                /* call_nargs is bounded by IR_CALL_MAX_ARGS (ir.h:81); clamp as
                 * a guard so a raised cap can't overflow these stack arrays. */
                if (nargs > IR_CALL_MAX_ARGS) nargs = IR_CALL_MAX_ARGS;
                int *target_reg = NULL;
                int *target_is_xmm = NULL;
                if (nargs > 0) {
                    target_reg = malloc((size_t)nargs * sizeof(int));
                    target_is_xmm = malloc((size_t)nargs * sizeof(int));
                    if (!target_reg || !target_is_xmm) {
                        fprintf(stderr, "fakecc: OOM\n");
                        exit(1);
                    }
                }
                int n_gp = 0, n_xmm = 0, n_stack = 0;
                int *arg_slot = NULL;
                int *arg_nslots = NULL;
                if (nargs > 0) {
                    arg_slot = malloc((size_t)nargs * sizeof(int));
                    arg_nslots = malloc((size_t)nargs * sizeof(int));
                    if (!arg_slot || !arg_nslots) {
                        fprintf(stderr, "fakecc: OOM\n");
                        exit(1);
                    }
                }
                int is_win = (target_current()->os == TOS_WINDOWS);
                int max_al = 16;
                int win_end_slot = 4;
                if (is_win) {
                    int slot = 4;
                    for (int k = 0; k < nargs; k++) {
                        int is_float = value_is_float_class(fn, inst->call_args[k]);
                        int vecb = is_float ? value_vec_bytes(fn, inst->call_args[k]) : 0;
                        if (k < 4) {
                            if (is_float) {
                                target_reg[k] = k; /* XMM0..3 */
                                target_is_xmm[k] = 1;
                            } else {
                                target_reg[k] = WIN64_ARG_REGS[k];
                                target_is_xmm[k] = 0;
                            }
                            arg_slot[k] = -1;
                            arg_nslots[k] = 0;
                        } else {
                            int nslots = win64_stack_slots(is_float, vecb);
                            if (nslots > 1)
                                stack_idx_align(&slot, nslots * 8);
                            target_reg[k] = -1;
                            target_is_xmm[k] = 0;
                            arg_slot[k] = slot;
                            arg_nslots[k] = nslots;
                            slot += nslots;
                        }
                    }
                    win_end_slot = slot;
                } else {
                    for (int k = 0; k < nargs; k++) {
                        int is_ld = value_is_ld(fn, inst->call_args[k]);
                        int is_float = !is_ld && value_is_float_class(fn, inst->call_args[k]);
                        int vecb = is_float ? value_vec_bytes(fn, inst->call_args[k]) : 0;
                        unsigned char flags = (inst->call_arg_on_stack && inst->call_arg_on_stack[k])
                                              ? inst->call_arg_on_stack[k] : 0;
                        int on_stack = flags & CALL_ARG_STACK;
                        int force_stack = on_stack || is_ld;
                        int pal = flags_stack_align(flags, vecb, is_ld ? 16 : 0);
                        int blob_n = call_arg_blob_bytes(inst, k);
                        arg_slot[k] = -1;
                        arg_nslots[k] = 0;
                        if (force_stack) {
                            int nslots = blob_n ? (blob_n + 7) / 8 : vec_nslots(vecb, is_ld);
                            if (nslots < 1) nslots = 1;
                            stack_idx_align(&n_stack, pal);
                            if (pal > max_al) max_al = pal;
                            target_reg[k] = -1;
                            target_is_xmm[k] = 0;
                            arg_slot[k] = n_stack;
                            arg_nslots[k] = nslots;
                            n_stack += nslots;
                        } else if (is_float) {
                            if (n_xmm < 8) {
                                target_reg[k] = n_xmm; /* XMM0..7 */
                                target_is_xmm[k] = 1;
                                n_xmm++;
                            } else {
                                int nslots = vec_nslots(vecb, 0);
                                stack_idx_align(&n_stack, pal);
                                if (pal > max_al) max_al = pal;
                                target_reg[k] = -1;
                                target_is_xmm[k] = 0;
                                arg_slot[k] = n_stack;
                                arg_nslots[k] = nslots;
                                n_stack += nslots;
                            }
                        } else {
                            if (n_gp < 6) {
                                target_reg[k] = SYSV_ARG_REGS[n_gp++];
                                target_is_xmm[k] = 0;
                            } else {
                                target_reg[k] = -1;
                                target_is_xmm[k] = 0;
                                arg_slot[k] = n_stack;
                                arg_nslots[k] = 1;
                                n_stack++;
                            }
                        }
                    }
                }
                int need_pad = 0;
                int call_out = 0;
                int aligned_call = (!is_win && max_al >= 32 && n_stack > 0);
                int stack_bytes = n_stack * 8;
                int win_total_bytes = 0;
                if (is_win) {
                    int total_slots = win_end_slot;
                    need_pad = (total_slots & 1);
                    win_total_bytes = (total_slots + need_pad) * 8;
                    emit_sub_rsp_imm32(&out->text, win_total_bytes);
                    for (int k = 4; k < nargs; k++) {
                        int off = 8 * arg_slot[k];
                        int vecb = value_is_float_class(fn, inst->call_args[k])
                            ? value_vec_bytes(fn, inst->call_args[k]) : 0;
                        if (vecb >= 16) {
                            ensure_reg_xmm(&out->text, inst->call_args[k],
                                           XMM_SCRATCH0, ra_xmm, gp_spill_area);
                            if (vecb >= 64)
                                emit_evex_vmovups_mem(&out->text, XMM_SCRATCH0,
                                                      REG_RSP, off, 1);
                            else if (vecb >= 32)
                                emit_vmovups_mem(&out->text, XMM_SCRATCH0,
                                                 REG_RSP, off, 1);
                            else
                                emit_movups_store_disp(&out->text, REG_RSP,
                                                       XMM_SCRATCH0, off);
                        } else if (value_is_float_class(fn, inst->call_args[k])) {
                            int w = value_width_of(fn, inst->call_args[k]);
                            ensure_reg_xmm(&out->text, inst->call_args[k],
                                           XMM_SCRATCH0, ra_xmm, gp_spill_area);
                            emit_sse_store_disp(&out->text, REG_RSP,
                                                XMM_SCRATCH0, off, w == 4);
                        } else {
                            int sr = materialize_stack_arg_gp(
                                &out->text, fn, ssa_def, ra, alloca_off,
                                inst->call_args[k]);
                            emit_store_rsp_off(&out->text, sr, off);
                        }
                    }
                } else if (aligned_call) {
                    stack_idx_align(&n_stack, max_al);
                    stack_bytes = n_stack * 8;
                    int slack = max_al;
                    /* Realign via rbp so we do not clobber GP arg homes
                     * (R11 previously held an outgoing eightbyte).  Restore
                     * the same way after the call.  A live VLA/alloca sits
                     * below the fixed frame, so save the current rsp and
                     * allocate from there instead of lea from rbp. */
                    if (fn->has_dyn_alloca) {
                        emit_store_spill(&out->text, REG_RSP,
                                         aligned_call_saved_sp_rbp_off);
                        emit_sub_rsp_imm32(&out->text, stack_bytes + slack);
                        emit_and_imm32(&out->text, REG_RSP, (int32_t)-max_al);
                    } else {
                        emit_lea_rbp(&out->text, REG_RSP,
                                     -(frame_down + stack_bytes + slack));
                        emit_and_imm32(&out->text, REG_RSP, (int32_t)-max_al);
                    }
                    for (int k = 0; k < nargs; k++) {
                        if (target_reg[k] >= 0) continue;
                        int off = 8 * arg_slot[k];
                        if (value_is_ld(fn, inst->call_args[k])) {
                            emit_ld_load_op(&out->text, out, fn, ssa_def,
                                            inst->call_args[k], ld_off);
                            emit_x87_fstpt_disp(&out->text, REG_RSP, off);
                            x87_note_pop(&x87);
                        } else if (call_arg_blob_bytes(inst, k)) {
                            emit_memcpy_to_addr(&out->text, REG_RSP, off,
                                                inst->call_args[k], ra,
                                                call_arg_blob_bytes(inst, k));
                        } else if (value_is_float_class(fn, inst->call_args[k])) {
                            int vb = value_vec_bytes(fn, inst->call_args[k]);
                            ensure_reg_xmm(&out->text, inst->call_args[k],
                                           XMM_SCRATCH0, ra_xmm, gp_spill_area);
                            if (vb >= 64)
                                emit_evex_vmovups_mem(&out->text, XMM_SCRATCH0,
                                                      REG_RSP, off, 1);
                            else if (vb >= 32)
                                emit_vmovups_mem(&out->text, XMM_SCRATCH0,
                                                 REG_RSP, off, 1);
                            else if (vb >= 16)
                                emit_movups_store_disp(&out->text, REG_RSP,
                                                       XMM_SCRATCH0, off);
                            else
                                emit_sse_store_disp(&out->text, REG_RSP,
                                                    XMM_SCRATCH0, off, 0);
                        } else {
                            int sr = materialize_stack_arg_gp(
                                &out->text, fn, ssa_def, ra, alloca_off,
                                inst->call_args[k]);
                            emit_store_rsp_off(&out->text, sr, off);
                        }
                    }
                } else {
                /* Alignment: before `call`, rsp must be 8 mod 16 (so the
                 * return address push restores 0 mod 16).  Entry after our
                 * return address is 0 mod 16; prologue is rbp? + CS pushes +
                 * fixed spill sub; curr_rsp_delta covers any open adjust.
                 * Pad when (prologue + n_stack*8) would leave rsp 0 mod 16.
                 * combine-stack-adjustments: coalesce pad + alignment holes
                 * into one sub before the next real push/store. */
                {
                    int prol = curr_prologue_stack + 8 * cs_count
                               + (omit_fp ? 0 : 8) + curr_rsp_delta;
                    int now = prol & 15;
                    need_pad = ((now + n_stack * 8) & 15) == 0;
                }
                int rsp_hole = need_pad ? 8 : 0;
                call_out = rsp_hole + n_stack * 8;

                /* Push stack-passed args right-to-left, inserting 8-byte
                 * holes so 16-aligned types sit on 16-byte boundaries. */
                for (int slot = n_stack - 1; slot >= 0; ) {
                    int found = -1;
                    for (int k = 0; k < nargs; k++) {
                        if (target_reg[k] >= 0) continue;
                        if (arg_slot[k] <= slot
                            && slot < arg_slot[k] + arg_nslots[k]) {
                            found = k;
                            break;
                        }
                    }
                    if (found < 0) {
                        rsp_hole += 8;
                        slot--;
                        continue;
                    }
                    if (slot != arg_slot[found] + arg_nslots[found] - 1) {
                        rsp_hole += 8;
                        slot--;
                        continue;
                    }
                    if (value_is_ld(fn, inst->call_args[found])) {
                        emit_ld_load_op(&out->text, out, fn, ssa_def,
                                        inst->call_args[found], ld_off);
                        emit_sub_rsp_imm32(&out->text, rsp_hole + 16);
                        rsp_hole = 0;
                        emit_x87_fstpt_rsp(&out->text);
                        x87_note_pop(&x87);
                        slot -= 2;
                    } else if (call_arg_blob_bytes(inst, found)) {
                        int bn = call_arg_blob_bytes(inst, found);
                        int ns = arg_nslots[found];
                        emit_sub_rsp_imm32(&out->text, rsp_hole + ns * 8);
                        rsp_hole = 0;
                        emit_memcpy_to_addr(&out->text, REG_RSP, 0,
                                            inst->call_args[found], ra, bn);
                        slot -= ns;
                    } else if (value_is_float_class(fn, inst->call_args[found])) {
                        int vb = value_vec_bytes(fn, inst->call_args[found]);
                        ensure_reg_xmm(&out->text, inst->call_args[found],
                                       XMM_SCRATCH0, ra_xmm, gp_spill_area);
                        if (rsp_hole) {
                            emit_sub_rsp_imm32(&out->text, rsp_hole);
                            rsp_hole = 0;
                        }
                        emit_xmm_push(&out->text, XMM_SCRATCH0, vb);
                        slot -= vec_nslots(vb, 0);
                    } else {
                        int sr = materialize_stack_arg_gp(
                            &out->text, fn, ssa_def, ra, alloca_off,
                            inst->call_args[found]);
                        if (rsp_hole) {
                            emit_sub_rsp_imm32(&out->text, rsp_hole + 8);
                            rsp_hole = 0;
                            emit_store_rsp_off(&out->text, sr, 0);
                        } else {
                            emit_push_r(&out->text, sr);
                        }
                        slot--;
                    }
                }
                if (rsp_hole) {
                    emit_sub_rsp_imm32(&out->text, rsp_hole);
                    rsp_hole = 0;
                }
                }
                free(arg_slot);
                free(arg_nslots);

                /* Place register arguments straight into their ABI homes.
                 * gcc -O0 emits one mov per arg; the old code push/pop-danced
                 * EVERY register arg whenever ANY two homes formed a rotate.
                 * Schedule the moves as a register permutation: a mov is
                 * emitted when its target holds no other pending source;
                 * genuine cycles get one push/pop each.
                 *
                 * An indirect callee is an extra GP node targeting R11:
                 * R11 is in the allocatable register set, so the callee can
                 * be homed in an arg target (and an arg can be homed in R11).
                 * Scheduling it with the args makes both clobber hazards
                 * explicit instead of loading it up front. */
                {
                    int has_callee = (inst->call_name == NULL);
                    int nn = 0;
                    for (int k = 0; k < nargs; k++)
                        if (target_reg[k] >= 0) nn++;
                    if (has_callee) nn++;
                    int *node_tgt  = xmalloc((size_t)(nn > 0 ? nn : 1) * sizeof(int));
                    char *node_xmm = xmalloc((size_t)(nn > 0 ? nn : 1));
                    int *node_val  = xmalloc((size_t)(nn > 0 ? nn : 1) * sizeof(int));
                    /* home: >=0 register, -1 spilled (reload into target),
                     * -2 pushed by cycle break (pop into target), -3 done.
                     * The allocator marks spills with a negative color (-2,
                     * not just REG_NONE), so normalize anything <0 to -1. */
                    int *node_home = xmalloc((size_t)(nn > 0 ? nn : 1) * sizeof(int));
                    int n = 0;
                    for (int k = 0; k < nargs; k++) {
                        if (target_reg[k] < 0) continue; /* stack-passed */
                        node_tgt[n] = target_reg[k];
                        node_xmm[n] = (char)target_is_xmm[k];
                        node_val[n] = inst->call_args[k];
                        if (target_is_xmm[k]) {
                            int h = (ra_xmm && inst->call_args[k] >= 0
                                     && inst->call_args[k] < ra_xmm->num_values)
                                    ? ra_xmm->reg[inst->call_args[k]] : -1;
                            node_home[n] = (h >= 0 && h < 16) ? h : -1;
                        } else {
                            /* Rematerializable GADDR / fused-skip ADD(param,imm):
                             * leave home unset so the placer remats into the
                             * ABI reg (combine_stack lea→push / lea→arg). */
                            int di = (inst->call_args[k] >= 0
                                      && inst->call_args[k] < nvals_f)
                                     ? ssa_def[inst->call_args[k]] : -1;
                            if (g_codegen_o1_mode
                                && peel_gaddr_name_unique(fn, ssa_def,
                                                          inst->call_args[k]))
                                node_home[n] = -1;
                            else if (g_codegen_o1_mode && di >= 0
                                     && fused_skip[di])
                                node_home[n] = -1;
                            else
                                node_home[n] = gp_home(ra, inst->call_args[k]);
                        }
                        n++;
                    }
                    if (has_callee) {
                        node_tgt[n] = REG_R11;
                        node_xmm[n] = 0;
                        node_val[n] = inst->call_callee;
                        node_home[n] = gp_home(ra, inst->call_callee);
                        n++;
                    }
                    int npending = n;
                    while (npending > 0) {
                        int moved = 0;
                        for (int k = 0; k < n && !moved; k++) {
                            if (node_home[k] == -3) continue;
                            int t = node_tgt[k];
                            int blocked = 0;
                            for (int m = 0; m < n; m++) {
                                if (m == k || node_home[m] == -3
                                    || node_xmm[m] != node_xmm[k])
                                    continue;
                                if (node_home[m] >= 0 && node_home[m] == t) {
                                    blocked = 1;
                                    break;
                                }
                            }
                            if (blocked) continue;
                            if (node_home[k] == -1) {
                                if (node_xmm[k])
                                    ensure_reg_xmm(&out->text, node_val[k], t,
                                                   ra_xmm, gp_spill_area);
                                else {
                                    const char *gan = g_codegen_o1_mode
                                        ? peel_gaddr_name_unique(fn, ssa_def,
                                                                 node_val[k])
                                        : NULL;
                                    if (gan) {
                                        int gsym = emit_module_find_symbol(
                                            out, gan);
                                        int here = (gsym >= 0
                                            && out->syms[gsym].shndx
                                                   != SECT_UNDEF);
                                        if (here) {
                                            size_t patch = emit_lea_rip(
                                                &out->text, t);
                                            emit_module_add_reloc(
                                                out, patch, R_X86_64_PC32,
                                                gsym, -4);
                                        } else {
                                            if (gsym < 0)
                                                gsym = emit_module_add_undefined(
                                                    out, gan);
                                            size_t patch = emit_load_rip(
                                                &out->text, t);
                                            emit_module_add_reloc(
                                                out, patch, R_X86_64_GOTPCREL,
                                                gsym, -4);
                                        }
                                    } else if (remat_add_imm(&out->text, fn,
                                                             ssa_def, ra,
                                                             alloca_off,
                                                             node_val[k], t)) {
                                        /* ADD(param/frame, imm) remat */
                                    } else {
                                        ensure_reg(&out->text, node_val[k], t,
                                                   ra);
                                    }
                                }
                            } else if (node_home[k] == -2) {
                                if (node_xmm[k])
                                    emit_xmm_pop(&out->text, t,
                                                 value_vec_bytes(fn, node_val[k]));
                                else
                                    emit_pop_r(&out->text, t);
                            } else if (node_home[k] != t) {
                                if (node_xmm[k])
                                    emit_xmm_copy(&out->text, t, node_home[k],
                                                  value_vec_bytes(fn, node_val[k]));
                                else
                                    emit_mov_rr(&out->text, t, node_home[k]);
                            }
                            node_home[k] = -3;
                            npending--;
                            moved = 1;
                        }
                        if (moved) continue;
                        /* Pure permutation cycle: save one blocked source and
                         * let the greedy pass drain the rest of the cycle. */
                        int picked = -1;
                        for (int k = 0; k < n; k++) {
                            if (node_home[k] >= 0) { picked = k; break; }
                        }
                        if (picked < 0) break; /* defensive: no infinite loop */
                        if (node_xmm[picked])
                            emit_xmm_push(&out->text, node_home[picked],
                                          value_vec_bytes(fn, node_val[picked]));
                        else
                            emit_push_r(&out->text, node_home[picked]);
                        node_home[picked] = -2;
                    }
                    free(node_tgt);
                    free(node_xmm);
                    free(node_val);
                    free(node_home);
                }
                if (is_win && inst->call_is_variadic) {
                    for (int k = 0; k < nargs && k < 4; k++) {
                        if (target_reg[k] >= 0 && target_is_xmm[k]) {
                            int w = value_width_of(fn, inst->call_args[k]);
                            if (w == 4)
                                emit_movd_gp_xmm(&out->text, WIN64_ARG_REGS[k], target_reg[k]);
                            else
                                emit_movq_gp_xmm(&out->text, WIN64_ARG_REGS[k], target_reg[k]);
                        }
                    }
                }
                if (!is_win) {
                    /* AL = vector-register count: required for variadic callees.
                     * Prefer the call's type (covers indirect non-variadic
                     * fn-ptrs); refine from a known TU definition. */
                    int need_al = inst->call_is_variadic;
                    if (inst->call_name) {
                        for (size_t fi = 0; fi < ir->functions.len; fi++) {
                            const IRFunction *cf = &ir->functions.data[fi];
                            if (cf->name && strcmp(cf->name, inst->call_name) == 0) {
                                need_al = cf->is_variadic;
                                break;
                            }
                        }
                    }
                    if (need_al) {
                        emit_byte(&out->text, 0xB0 | REG_RAX); /* mov al, imm8 */
                        emit_byte(&out->text, (uint8_t)n_xmm);
                    }
                }

                if (inst->call_name) {
                    /* Direct named call: emit call rel32 with a cross-function patch. */
                    size_t poff = emit_call_rel32(&out->text);
                    size_t aft = out->text.len;
                    if (num_call_patches >= cap_call_patches) {
                        cap_call_patches = cap_call_patches ? cap_call_patches * 2 : 8;
                        call_patches = xrealloc(call_patches,
                                                 cap_call_patches * sizeof(CallPatch));
                    }
                    call_patches[num_call_patches].patch_off = poff;
                    call_patches[num_call_patches].callee = xstrdup(inst->call_name);
                    call_patches[num_call_patches].after_off = aft;
                    num_call_patches++;
                    if (want_debug && dbg_func_idx >= 0) {
                        /* Record DW_TAG_call_site so DW_OP_entry_value can
                         * recover outer-frame parameter values. */
                        int entry_dwarf[64];
                        for (int p = 0; p < nparams && p < 64; p++) {
                            if (arrive_reg[p] < 0) entry_dwarf[p] = -1;
                            else if (arrive_is_xmm[p])
                                entry_dwarf[p] = 17 + arrive_reg[p];
                            else
                                entry_dwarf[p] = reg_to_dwarf(arrive_reg[p]);
                        }
                        DebugCallSite cs;
                        memset(&cs, 0, sizeof(cs));
                        cs.call_pc = aft - 5; /* E8 + rel32 */
                        cs.return_pc = aft;
                        cs.callee_name = inst->call_name
                                         ? xstrdup(inst->call_name) : NULL;
                        /* Count register-passed GP/XMM args only. */
                        int ncs = 0;
                        for (int k = 0; k < nargs; k++)
                            if (target_reg[k] >= 0) ncs++;
                        if (ncs > 0) {
                            cs.params = xmalloc((size_t)ncs * sizeof(DebugCallSiteParam));
                            cs.num_params = (size_t)ncs;
                            int pi = 0;
                            for (int k = 0; k < nargs; k++) {
                                if (target_reg[k] < 0) continue;
                                DebugCallSiteParam *cp = &cs.params[pi++];
                                memset(cp, 0, sizeof(*cp));
                                if (target_is_xmm[k])
                                    cp->dwarf_reg = 17 + target_reg[k];
                                else
                                    cp->dwarf_reg = reg_to_dwarf(target_reg[k]);
                                Buffer cv; buffer_init(&cv);
                                if (!synth_call_value(fn, inst->call_args[k], j,
                                                      entry_dwarf, nparams,
                                                      &cv, 0)
                                    || cv.len == 0) {
                                    /* Fallback: the ABI register at the call
                                     * (best-effort; may fail for outer frames
                                     * when the reg is caller-saved). gdb 8.2
                                     * requires DW_OP_reg in a call-value
                                     * expression to carry DW_OP_piece. */
                                    if (cp->dwarf_reg >= 0 && cp->dwarf_reg <= 31) {
                                        cv_u8(&cv, (uint8_t)(CV_OP_reg0 + cp->dwarf_reg));
                                        cv_u8(&cv, 0x93); /* DW_OP_piece */
                                        cv_uleb(&cv, 4);  /* int is 4 bytes */
                                    }
                                }
                                cp->value_expr_len = cv.len;
                                if (cv.len) {
                                    cp->value_expr = xmalloc(cv.len);
                                    memcpy(cp->value_expr, cv.data, cv.len);
                                }
                                buffer_free(&cv);
                            }
                        }
                        emit_module_add_dbg_call_site(out, dbg_func_idx, &cs);
                        debug_call_site_release(&cs);
                    }
                } else {
                    /* Indirect call: the callee is already in R11.  Emit
                     * `call *%r11` (FF /2). */
                    size_t call_pc = out->text.len;
                    emit_indirect_call(&out->text, REG_R11);
                    size_t aft = out->text.len;
                    if (want_debug && dbg_func_idx >= 0) {
                        int entry_dwarf[64];
                        for (int p = 0; p < nparams && p < 64; p++) {
                            if (arrive_reg[p] < 0) entry_dwarf[p] = -1;
                            else if (arrive_is_xmm[p])
                                entry_dwarf[p] = 17 + arrive_reg[p];
                            else
                                entry_dwarf[p] = reg_to_dwarf(arrive_reg[p]);
                        }
                        DebugCallSite cs;
                        memset(&cs, 0, sizeof(cs));
                        cs.call_pc = call_pc;
                        cs.return_pc = aft;
                        cs.callee_name = NULL;
                        int ncs = 0;
                        for (int k = 0; k < nargs; k++)
                            if (target_reg[k] >= 0) ncs++;
                        if (ncs > 0) {
                            cs.params = xmalloc((size_t)ncs * sizeof(DebugCallSiteParam));
                            cs.num_params = (size_t)ncs;
                            int pi = 0;
                            for (int k = 0; k < nargs; k++) {
                                if (target_reg[k] < 0) continue;
                                DebugCallSiteParam *cp = &cs.params[pi++];
                                memset(cp, 0, sizeof(*cp));
                                if (target_is_xmm[k])
                                    cp->dwarf_reg = 17 + target_reg[k];
                                else
                                    cp->dwarf_reg = reg_to_dwarf(target_reg[k]);
                                Buffer cv; buffer_init(&cv);
                                if (!synth_call_value(fn, inst->call_args[k], j,
                                                      entry_dwarf, nparams,
                                                      &cv, 0)
                                    || cv.len == 0) {
                                    /* Fallback: the ABI register. gdb 8.2
                                     * requires DW_OP_reg in a call-value
                                     * expression to carry DW_OP_piece. */
                                    if (cp->dwarf_reg >= 0 && cp->dwarf_reg <= 31) {
                                        cv_u8(&cv, (uint8_t)(CV_OP_reg0 + cp->dwarf_reg));
                                        cv_u8(&cv, 0x93); /* DW_OP_piece */
                                        cv_uleb(&cv, 4);  /* int is 4 bytes */
                                    }
                                }
                                cp->value_expr_len = cv.len;
                                if (cv.len) {
                                    cp->value_expr = xmalloc(cv.len);
                                    memcpy(cp->value_expr, cv.data, cv.len);
                                }
                                buffer_free(&cv);
                            }
                        }
                        emit_module_add_dbg_call_site(out, dbg_func_idx, &cs);
                        debug_call_site_release(&cs);
                    }
                }

                /* Tear down stack args + padding. */
                if (is_win) {
                    if (win_total_bytes > 0) emit_add_rsp_imm32(&out->text, win_total_bytes);
                } else if (aligned_call) {
                    if (fn->has_dyn_alloca)
                        emit_load_spill(&out->text, REG_RSP,
                                        aligned_call_saved_sp_rbp_off);
                    else
                        emit_lea_rbp(&out->text, REG_RSP, -frame_down);
                } else {
                    int cleanup = call_out;
                    if (cleanup > 0) emit_add_rsp_imm32(&out->text, cleanup);
                }

                if (inst->x87_pair && inst->a >= 0) {
                    /* X87 aggregate: st0 (16-byte) or st0/st1 (32-byte
                     * `_Complex long double`).  Store into the caller slot. */
                    ensure_reg(&out->text, inst->a, REG_RCX, ra);
                    emit_x87_fstptRCX(&out->text);
                    if (inst->imm != 16) {
                        emit_add_imm32(&out->text, REG_RCX, 16);
                        emit_x87_fstptRCX(&out->text);
                    }
                } else if (!inst->x87_pair && inst->dst < 0 && inst->a >= 0
                           && inst->imm >= 1 && inst->imm <= 2) {
                    /* INTEGER register-returned struct: RAX(/RDX) → slot. */
                    int slot_off = 0;
                    if (fold_ptr_off(fn, ssa_def, alloca_off, inst->a,
                                     &slot_off, 0)) {
                        emit_store_disp(&out->text, REG_RBP, REG_RAX,
                                        slot_off, 8);
                        if (inst->imm > 1)
                            emit_store_disp(&out->text, REG_RBP, REG_RDX,
                                            slot_off + 8, 8);
                    } else {
                        ensure_reg(&out->text, inst->a, REG_RCX, ra);
                        emit_store_base_off(&out->text, REG_RCX, REG_RAX, 0);
                        if (inst->imm > 1)
                            emit_store_base_off(&out->text, REG_RCX, REG_RDX, 8);
                    }
                } else {

                /* Multi-eightbyte aggregate return: SysV assigns INTEGER
                 * eightbytes to RAX then RDX and SSE eightbytes to XMM0
                 * then XMM1, independently.  Save hi first so capturing lo
                 * cannot clobber it. */
                int ret_lo_f = (inst->dst >= 0) && value_is_float_class(fn, inst->dst);
                int ret_hi_f = (inst->b >= 0) && value_is_float_class(fn, inst->b);
                int hi_src_gp = -1, hi_src_xmm = -1;
                if (inst->b >= 0) {
                    if (ret_lo_f && ret_hi_f) hi_src_xmm = 1;      /* XMM1 */
                    else if (!ret_lo_f && ret_hi_f) hi_src_xmm = 0; /* XMM0 */
                    else if (ret_lo_f && !ret_hi_f) hi_src_gp = REG_RAX;
                    else hi_src_gp = REG_RDX;
                }

                /* GP hi in RDX with an INTEGER lo: capturing lo only moves or
                 * spills RAX, so RDX survives and the push/pop save is not
                 * needed; copy RDX to hi's home after capturing lo. */
                int defer_hi_gp = (inst->b >= 0 && hi_src_gp == REG_RDX && !ret_lo_f);
                if (inst->b >= 0 && !defer_hi_gp) {
                    if (hi_src_xmm >= 0) {
                        emit_sub_rsp_imm32(&out->text, 8);
                        emit_sse_store_rsp(&out->text, hi_src_xmm);
                    } else {
                        emit_push_r(&out->text, hi_src_gp);
                    }
                }

                if (inst->dst >= 0 && value_is_ld(fn, inst->dst)) {
                    /* long double result comes back in st0 (SysV ld ABI).
                     * Always capture into ld_off — keeping a call result
                     * resident races with FPEXT/FPTOSI and with the next
                     * call's flush (strtod = (double)strtofp_body(...)). */
                    x87_clear(&x87);
                    x87_note_push(&x87, inst->dst);
                    emit_ld_store(&out->text, inst->dst, ld_off);
                    x87_note_pop(&x87);
                } else if (inst->dst >= 0 && value_is_float_class(fn, inst->dst)) {
                    /* Float result comes back in XMM0 (SysV float ABI).  Move
                     * it to dst's XMM home, or spill.  Void: dst == -1. */
                    if (dr >= 0 && dr != 0)
                        emit_xmm_copy(&out->text, dr, 0, value_vec_bytes(fn, inst->dst));
                    else if (dr < 0)
                        spill_if_needed_xmm(&out->text, inst->dst, 0,
                                            ra_xmm, gp_spill_area);
                } else if (inst->dst >= 0) {
                    /* Result is in RAX; move to dst home (or spill).  A void
                     * call has dst == -1 (no result) — leave RAX alone.
                     * Sole CBR use: keep RAX (sieve if (is_prime())). */
                    if (inst->dst < nvals_f && raw_uses[inst->dst] == 0
                        && !ret_only[inst->dst]) {
                        /* Unused result (printf return discarded): do not
                         * shuttle RAX into a GP home (avoids mov %rax,%rsi
                         * before rematerialized `return 0`). */
                        rax_holder = -1;
                    } else if (inst->dst < nvals_f && call_store_off[inst->dst] != 0) {
                        /* Sole STORE to frame — movl %eax, off(%rbp). */
                        int sw = call_store_w[inst->dst] > 0
                                 ? call_store_w[inst->dst] : 4;
                        emit_store_disp(&out->text, REG_RBP, REG_RAX,
                                        call_store_off[inst->dst], sw);
                        rax_holder = -1;
                    } else if (inst->dst < nvals_f && call_cbr_rax[inst->dst]) {
                        rax_holder = inst->dst;
                    } else if (inst->dst < nvals_f && ret_only[inst->dst]) {
                        /* Sole RETURN use: leave in RAX (no home shuttle). */
                        rax_holder = inst->dst;
                    } else if (dr >= 0) {
                        if (dr != REG_RAX) emit_mov_rr(&out->text, dr, REG_RAX);
                    } else {
                        spill_if_needed(&out->text, inst->dst, REG_RAX, ra);
                    }
                }

                if (inst->b >= 0) {
                    if (hi_src_xmm >= 0) {
                        int br = (ra_xmm && inst->b < ra_xmm->num_values)
                                 ? ra_xmm->reg[inst->b] : -1;
                        if (br >= 0) {
                            emit_sse_load_rsp(&out->text, br);
                            emit_add_rsp_imm32(&out->text, 8);
                        } else {
                            emit_sse_load_rsp(&out->text, XMM_SCRATCH0);
                            emit_add_rsp_imm32(&out->text, 8);
                            spill_if_needed_xmm(&out->text, inst->b,
                                                XMM_SCRATCH0, ra_xmm,
                                                gp_spill_area);
                        }
                    } else {
                        int br = (ra && inst->b < ra->num_values)
                                 ? ra->reg[inst->b] : -1;
                        if (defer_hi_gp) {
                            if (br >= 0) {
                                if (br != REG_RDX)
                                    emit_mov_rr(&out->text, br, REG_RDX);
                            } else {
                                spill_if_needed(&out->text, inst->b, REG_RDX, ra);
                            }
                        } else if (br >= 0)
                            emit_pop_r(&out->text, br);
                        else {
                            emit_pop_r(&out->text, REG_RCX);
                            spill_if_needed(&out->text, inst->b, REG_RCX, ra);
                        }
                    }
                }
                } /* !x87_pair && !direct ret slot */
                free(target_reg);
                free(target_is_xmm);
                break;
            }

            case IR_ASM: {
                emit_ir_asm(&out->text, out, fn, inst, ra, ssa_def, alloca_off);
                break;
            }

            case IR_RETURN: {
                /* Naked: compiler must not inject epilogue/ret — the asm body
                 * owns control flow (jmp/iretq/sysretq/ret). */
                if (fn->is_naked) break;
                /* x87_pair / scalar ld paths reload into st0 below. */
                if (x87.depth > 0 && !(inst->a >= 0 && x87.v[0] == inst->a
                                       && value_is_ld(fn, inst->a) && !inst->x87_pair))
                    x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                /* Void function: bare `return;` — no value in a.
                 * SysV multi-eightbyte returns: INTEGER eightbytes go to
                 * RAX then RDX; SSE eightbytes go to XMM0 then XMM1. */
                if (inst->x87_pair && inst->a >= 0) {
                    /* 16-byte X87: fldt once into st0.  32-byte complex:
                     * load imag first so the subsequent fldt of real
                     * leaves st0=real, st1=imag. */
                    ensure_reg(&out->text, inst->a, REG_RCX, ra);
                    if (inst->imm == 16) {
                        emit_x87_fldtRCX(&out->text);
                    } else {
                        emit_add_imm32(&out->text, REG_RCX, 16);
                        emit_x87_fldtRCX(&out->text);
                        emit_add_imm32(&out->text, REG_RCX, -16);
                        emit_x87_fldtRCX(&out->text);
                    }
                } else if (inst->a != -1 && inst->b != -1) {
                    int a_f = value_is_float_class(fn, inst->a);
                    int b_f = value_is_float_class(fn, inst->b);
                    if (!a_f && !b_f) {
                        /* Both INTEGER: RDX is a codegen scratch (never an
                         * allocated home), so loading hi directly into RDX
                         * cannot clobber lo, and loading lo into RAX cannot
                         * clobber RDX. */
                        ensure_reg(&out->text, inst->b, REG_RDX, ra);
                        if (g_codegen_o1_mode && inst->a >= 0 && inst->a < nvals_f
                            && ret_only[inst->a] && ssa_def[inst->a] >= 0
                            && fn->insts.data[ssa_def[inst->a]].op == IR_CONST
                            && !fn->insts.data[ssa_def[inst->a]].is_float) {
                            const IRInst *cd = &fn->insts.data[ssa_def[inst->a]];
                            if (cd->width > 0 && cd->width <= 4)
                                emit_mov_imm32(&out->text, REG_RAX, (int32_t)cd->imm);
                            else
                                emit_mov_imm64(&out->text, REG_RAX, cd->imm);
                        } else
                            ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    } else if (a_f && b_f) {
                        ensure_reg_xmm(&out->text, inst->b, XMM_SCRATCH0,
                                       ra_xmm, gp_spill_area);
                        ensure_reg_xmm(&out->text, inst->a, 0, ra_xmm,
                                       gp_spill_area); /* XMM0 */
                        if (XMM_SCRATCH0 != 1)
                            emit_sse_mov_rr(&out->text, 1, XMM_SCRATCH0);
                    } else if (a_f) {
                        /* lo SSE, hi INTEGER — hi is the first INTEGER (RAX). */
                        ensure_reg(&out->text, inst->b, REG_RAX, ra);
                        ensure_reg_xmm(&out->text, inst->a, 0, ra_xmm,
                                       gp_spill_area);
                    } else {
                        /* lo INTEGER, hi SSE — hi is the first SSE (XMM0). */
                        ensure_reg_xmm(&out->text, inst->b, 0, ra_xmm,
                                       gp_spill_area); /* XMM0 */
                        ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    }
                } else if (inst->a != -1) {
                    if (value_is_ld(fn, inst->a)) {
                        int __ix = x87_find(&x87, inst->a);
                        if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
                        else if (__ix < 0) {
                            if (x87.depth >= X87_MAX_DEPTH)
                                x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                            emit_ld_load_op(&out->text, out, fn, ssa_def,
                                            inst->a, ld_off);
                            x87_note_push(&x87, inst->a);
                        }
                        x87_note_pop(&x87); /* ownership transferred to ABI */
                    } else if (value_is_float_class(fn, inst->a))
                        ensure_reg_xmm(&out->text, inst->a, 0, ra_xmm,
                                       gp_spill_area); /* XMM0 */
                    else if (rax_holder == inst->a) {
                        /* Already in RAX from a ret_only def. */
                    } else if (inst->a >= 0 && inst->a < nvals_f
                               && ret_only[inst->a]
                               && ssa_def[inst->a] >= 0) {
                        const IRInst *cd = &fn->insts.data[ssa_def[inst->a]];
                        if (cd->op == IR_CONST && !cd->is_float) {
                            if (cd->width > 0 && cd->width <= 4)
                                emit_mov_imm32(&out->text, REG_RAX,
                                               (int32_t)cd->imm);
                            else
                                emit_mov_imm64(&out->text, REG_RAX, cd->imm);
                        } else
                            ensure_reg(&out->text, inst->a, REG_RAX, ra);
                    } else
                        ensure_reg(&out->text, inst->a, REG_RAX, ra);
                }
                rax_holder = -1;
                if (fn->is_naked)
                    emit_byte(&out->text, 0xC3);
                else if (share_epi && !((int)j == last_ret && !needs_ret)) {
                    if (n_epi_jmps >= cap_epi_jmps) {
                        cap_epi_jmps = cap_epi_jmps ? cap_epi_jmps * 2 : 8;
                        epi_jmps = xrealloc(epi_jmps, (size_t)cap_epi_jmps * sizeof(size_t));
                    }
                    epi_jmps[n_epi_jmps++] = emit_jmp_rel32(&out->text);
                } else {
                    if (share_epi && epi_off == (size_t)-1)
                        epi_off = out->text.len;
                    emit_epilogue(&out->text, prologue_stack, cs_used,
                                  fn->has_dyn_alloca, omit_fp);
                }
                break;
            }

            case IR_FADD:
            case IR_FSUB:
            case IR_FMUL:
            case IR_FDIV: {
                if (value_is_ld(fn, inst->dst)) {
                    /* Multi-slot x87: prefer st(i) forms so a resident operand
                     * is never duplicated with fld st(i)+faddp. */
                    int commutative = (inst->op == IR_FADD || inst->op == IR_FMUL);
                    int left = inst->a, right = inst->b;
                    int op_base; /* low opcode nibble family for st(i) forms */
                    switch (inst->op) {
                    case IR_FADD: op_base = 0xC0; break;
                    case IR_FMUL: op_base = 0xC8; break;
                    case IR_FSUB: op_base = 0xE0; break;
                    default:     op_base = 0xF0; break; /* FDIV */
                    }
                    uint32_t rf32 = 0; int rspec = 0;
                    int right_f32 = commutative && ld_is_const(fn, ssa_def, right)
                        && ld_const_as_f32(out, ld_const_name(fn, ssa_def, right), &rf32, &rspec);
                    if (!right_f32 && commutative && ld_is_const(fn, ssa_def, left)
                        && ld_const_as_f32(out, ld_const_name(fn, ssa_def, left), &rf32, &rspec)) {
                        int tmp = left; left = right; right = tmp; right_f32 = 1;
                    }

                    if (right_f32) {
                        int il = x87_find(&x87, left);
                        if (il > 0) x87_fxch_state(&out->text, &x87, il);
                        else if (il < 0) {
                            while (x87.depth >= X87_MAX_DEPTH)
                                x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                            emit_ld_load_op(&out->text, out, fn, ssa_def, left, ld_off);
                            x87_note_push(&x87, left);
                        }
                        /* fmuls/fadds rename st0 — spill if left is still live. */
                        x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses, left);
                        int fsym = emit_rodata_f32_sym(out, rf32);
                        emit_byte(&out->text, 0xD8);
                        emit_modrm(&out->text, 0, inst->op == IR_FMUL ? 1 : 0, 5);
                        size_t patch = out->text.len;
                        emit_int32(&out->text, 0);
                        emit_module_add_reloc(out, patch, R_X86_64_PC32, fsym, -4);
                        if (x87.depth > 0) x87.v[0] = inst->dst;
                        /* Homes are reloaded by CALL/FCMP; keep them valid even
                         * when the sole use is such a reload (raw_uses==1). */
                        if (inst->dst >= 0 && ld_off && ld_off[inst->dst] != 0
                            && x87_find(&x87, inst->dst) >= 0
                            && x87_later_home_uses(fn, skip_body, fused_skip, j,
                                                   inst->dst)) {
                            int di = x87_find(&x87, inst->dst);
                            emit_x87_fld_sti(&out->text, di);
                            x87_note_push(&x87, inst->dst);
                            emit_x87_fstpt_disp(&out->text, REG_RBP,
                                                ld_off[inst->dst]);
                            x87_note_pop(&x87);
                        }
                        break;
                    }

                    int il = x87_find(&x87, left);
                    int ir = x87_find(&x87, right);
                    int right_dying = raw_uses && right >= 0 && raw_uses[right] == 1;

                    if (il >= 0 && ir >= 0) {
                        if (commutative && right_dying) {
                            /* st(k) = st(k) op st0; pop — consume right at st0. */
                            if (ir != 0) x87_fxch_state(&out->text, &x87, ir);
                            il = x87_find(&x87, left);
                            if (il <= 0) {
                                /* left became st0 somehow; swap back. */
                                if (il == 0 && x87.depth >= 2)
                                    x87_fxch_state(&out->text, &x87, 1);
                                il = x87_find(&x87, left);
                            }
                            if (il > 0) {
                                emit_x87_arith_pop_sti(&out->text, op_base, il);
                                x87.v[il] = inst->dst;
                                x87_note_pop(&x87);
                            } else {
                                /* Fallback: faddp st1 form after forcing order. */
                                emit_x87_arith_pop(&out->text, op_base == 0xC0 ? 0xC1
                                                   : op_base == 0xC8 ? 0xC9
                                                   : op_base == 0xE0 ? 0xE1 : 0xF1);
                                if (x87.depth >= 2) {
                                    x87.v[1] = inst->dst;
                                    x87_note_pop(&x87);
                                } else if (x87.depth == 1) {
                                    x87.v[0] = inst->dst;
                                }
                            }
                        } else if (commutative) {
                            /* Keep right; replace left in st0: fadd st(ir). */
                            if (il != 0) x87_fxch_state(&out->text, &x87, il);
                            ir = x87_find(&x87, right);
                            x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses, left);
                            if (ir > 0) {
                                emit_x87_arith_sti(&out->text, op_base, ir);
                                x87.v[0] = inst->dst;
                            } else if (ir == 0) {
                                /* same value both sides — rare. */
                                emit_x87_arith_sti(&out->text, op_base, 0);
                                x87.v[0] = inst->dst;
                            }
                        } else {
                            /* Non-comm: st0=left, then need right. Prefer
                             * push right + reverse-pop op into st1 slot. */
                            if (il != 0) x87_fxch_state(&out->text, &x87, il);
                            ir = x87_find(&x87, right);
                            x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses, left);
                            if (ir > 0) {
                                emit_x87_fld_sti(&out->text, ir);
                                x87_note_push(&x87, right);
                            } else if (ir < 0) {
                                emit_ld_load_op(&out->text, out, fn, ssa_def, right, ld_off);
                                x87_note_push(&x87, right);
                            }
                            /* st0=right, st1=left: use reverse pop (fsubrp/fdivrp). */
                            {
                                int rpop = (inst->op == IR_FSUB) ? 0xE9
                                         : (inst->op == IR_FDIV) ? 0xF9
                                         : (op_base == 0xC0 ? 0xC1 : 0xC9);
                                emit_x87_arith_pop(&out->text, rpop);
                                if (x87.depth >= 2) {
                                    x87.v[1] = inst->dst;
                                    x87_note_pop(&x87);
                                } else if (x87.depth == 1) {
                                    x87.v[0] = inst->dst;
                                }
                            }
                        }
                        break;
                    }

                    /* One or both not resident: materialize without duplicating
                     * a resident peer via fld st(i) when avoidable. */
                    if (il < 0 && ir < 0) {
                        while (x87.depth >= X87_MAX_DEPTH - 1)
                            x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, left, ld_off);
                        x87_note_push(&x87, left);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, right, ld_off);
                        x87_note_push(&x87, right);
                        {
                            int rpop = commutative ? (op_base == 0xC0 ? 0xC1 : 0xC9)
                                     : (inst->op == IR_FSUB ? 0xE9 : 0xF9);
                            emit_x87_arith_pop(&out->text, rpop);
                            if (x87.depth >= 2) {
                                x87.v[1] = inst->dst;
                                x87_note_pop(&x87);
                            }
                        }
                    } else if (il >= 0 && ir < 0) {
                        if (il != 0) x87_fxch_state(&out->text, &x87, il);
                        x87_mirror_if_multiuse(&out->text, &x87, ld_off, raw_uses, left);
                        while (x87.depth >= X87_MAX_DEPTH)
                            x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, right, ld_off);
                        x87_note_push(&x87, right);
                        {
                            int rpop = commutative ? (op_base == 0xC0 ? 0xC1 : 0xC9)
                                     : (inst->op == IR_FSUB ? 0xE9 : 0xF9);
                            emit_x87_arith_pop(&out->text, rpop);
                            if (x87.depth >= 2) {
                                x87.v[1] = inst->dst;
                                x87_note_pop(&x87);
                            }
                        }
                    } else { /* il < 0 && ir >= 0 */
                        if (commutative) {
                            if (ir != 0) x87_fxch_state(&out->text, &x87, ir);
                            while (x87.depth >= X87_MAX_DEPTH)
                                x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                            emit_ld_load_op(&out->text, out, fn, ssa_def, left, ld_off);
                            x87_note_push(&x87, left);
                            /* st0=left, st1=right: faddp -> right slot */
                            emit_x87_arith_pop(&out->text, op_base == 0xC0 ? 0xC1 : 0xC9);
                            if (x87.depth >= 2) {
                                x87.v[1] = inst->dst;
                                x87_note_pop(&x87);
                            }
                        } else {
                            while (x87.depth >= X87_MAX_DEPTH - 1)
                                x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                            emit_ld_load_op(&out->text, out, fn, ssa_def, left, ld_off);
                            x87_note_push(&x87, left);
                            ir = x87_find(&x87, right);
                            if (ir > 0) {
                                emit_x87_fld_sti(&out->text, ir);
                                x87_note_push(&x87, right);
                            }
                            emit_x87_arith_pop(&out->text,
                                inst->op == IR_FSUB ? 0xE9 : 0xF9);
                            if (x87.depth >= 2) {
                                x87.v[1] = inst->dst;
                                x87_note_pop(&x87);
                            }
                        }
                    }
                    break;
                }
                /* dst = a op b.  Prefer dst's XMM home as the accumulator
                 * (gcc -O0).  When b is spilled, use addsd/divsd mem form.
                 * Materialize b before writing acc — b may share dst's home. */
                int is_float = (inst->width == 4);
                int acc = (dr >= 0) ? dr : XMM_SCRATCH0;
                int op;
                switch (inst->op) {
                case IR_FADD: op = 0x58; break;
                case IR_FSUB: op = 0x5C; break;
                case IR_FMUL: op = 0x59; break;
                default:      op = 0x5E; break; /* FDIV */
                }
                if (alu_ld_at[j] >= 0) {
                    size_t ldi = (size_t)alu_ld_at[j];
                    const IRInst *ld = &fn->insts.data[ldi];
                    IRValue other = (inst->a == ld->dst) ? inst->b : inst->a;
                    int ptr_off = 0;
                    int lfolded = fold_ptr_off(fn, ssa_def, alloca_off, ld->a, &ptr_off, 0);
                    IRValue af_base = -1, af_idx = -1;
                    int af_sc = 0, af_disp = 0, af_kind = AF_NONE;
                    if (!lfolded) {
                        int af_sole = ld->a < 0 || raw_uses[ld->a] <= 1;
                        int af_adj = ld->a >= 0 && ld->a < fn->next_value_id
                                     && ssa_def[ld->a] >= 0
                                     && cg_real_delta(fn, ssa_def[ld->a], ldi) == 0
                                     && af_sole;
                        if (local_abs_af(ir, fn, ssa_def, alloca_off, ld->a,
                                         &af_base, &af_idx, &af_sc, &af_disp)) {
                            af_kind = AF_SIB;
                        } else {
                            int k = classify_ptr_addr(fn, ssa_def, alloca_off, ld->a,
                                                      &af_base, &af_idx, &af_sc, &af_disp);
                            if (k == AF_RBP_IDX
                                || (k != AF_NONE
                                    && (af_adj || af_disp_only_ok(fn, ssa_def, ld->a, af_base, af_idx))))
                                af_kind = k;
                        }
                        if (af_kind != AF_NONE && af_idx >= 0) {
                            IRValue inner = af_idx;
                            int psc = 0;
                            if (peel_sib_scale(fn, ssa_def, af_idx, &inner, &psc)) {
                                af_idx = inner;
                                af_sc = psc;
                            }
                        }
                    }
                    ensure_reg_xmm(&out->text, other, acc, ra_xmm, gp_spill_area);
                    if (lfolded) {
                        emit_sse_arith_disp(&out->text, op, acc, REG_RBP, ptr_off, is_float);
                    } else if (af_kind == AF_RBP_IDX) {
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        if (af_idx >= 0)
                            emit_sse_arith_sib(&out->text, op, acc, REG_RBP, idx_r,
                                               af_sc, af_disp, is_float);
                        else
                            emit_sse_arith_disp(&out->text, op, acc, REG_RBP, af_disp, is_float);
                    } else if (af_kind == AF_SIB) {
                        const char *gn = peel_gaddr_name(fn, ssa_def, af_base);
                        int gsym = (gn && gaddr_is_local_abs(ir, gn))
                                   ? emit_module_find_symbol(out, gn) : -1;
                        int abs_ok = gsym >= 0
                                     && out->syms[gsym].shndx != SECT_UNDEF;
                        int idx_r = af_idx >= 0 ? ensure_index(&out->text, af_idx, ra) : -1;
                        if (abs_ok) {
                            size_t patch = emit_sse_arith_abs32(
                                &out->text, op, acc, idx_r, af_sc, is_float);
                            emit_module_add_reloc(out, patch, R_X86_64_32S,
                                                  gsym, af_disp);
                        } else {
                            int base_r = af_sib_base_reg(&out->text, af_base, idx_r, ra);
                            if (af_idx >= 0)
                                emit_sse_arith_sib(&out->text, op, acc, base_r, idx_r,
                                                   af_sc, af_disp, is_float);
                            else
                                emit_sse_arith_disp(&out->text, op, acc, base_r, af_disp, is_float);
                        }
                    } else {
                        int ptr_r = ensure_ptr(&out->text, ld->a, ra, 1);
                        emit_sse_arith_via_ptr(&out->text, op, acc, ptr_r, is_float);
                    }
                    if (dr < 0)
                        spill_if_needed_xmm(&out->text, inst->dst, acc, ra_xmm, gp_spill_area);
                    else if (dr != acc)
                        emit_sse_mov_rr(&out->text, dr, acc);
                    break;
                }
                IRValue fa_v = inst->a, fb_v = inst->b;
                int ar = (ra_xmm && fa_v >= 0 && fa_v < ra_xmm->num_values)
                         ? ra_xmm->reg[fa_v] : -1;
                int br = (ra_xmm && fb_v >= 0 && fb_v < ra_xmm->num_values)
                         ? ra_xmm->reg[fb_v] : -1;
                /* Commutative FADD/FMUL: swap when b already lives in acc so
                 * the op runs in-place without a 2-movaps shuffle via xmm15. */
                if ((inst->op == IR_FADD || inst->op == IR_FMUL)
                    && br >= 0 && br == acc && ar != acc) {
                    IRValue tv = fa_v; fa_v = fb_v; fb_v = tv;
                    int tr = ar; ar = br; br = tr;
                }
                int mem_off = 0, use_mem = 0;
                if (br < 0 && ra_xmm && fb_v >= 0
                    && fb_v < ra_xmm->num_values
                    && ra_xmm->spill_slot[fb_v] >= 0) {
                    mem_off = spill_offset_xmm(ra_xmm->spill_slot[fb_v],
                                               gp_spill_area);
                    use_mem = 1;
                }
                if (use_mem) {
                    ensure_reg_xmm(&out->text, fa_v, acc, ra_xmm,
                                   gp_spill_area);
                    emit_sse_arith_disp(&out->text, op, acc, REG_RBP, mem_off,
                                        is_float);
                } else if (fa_v == fb_v) {
                    /* Self-op `x * x` / `x + x`: reuse acc directly. */
                    ensure_reg_xmm(&out->text, fa_v, acc, ra_xmm,
                                   gp_spill_area);
                    emit_sse_arith(&out->text, op, acc, acc, is_float);
                } else {
                    int bsrc = XMM_SCRATCH1;
                    if (br >= 0 && br != acc) bsrc = br;
                    ensure_reg_xmm(&out->text, fb_v, bsrc, ra_xmm,
                                   gp_spill_area);
                    ensure_reg_xmm(&out->text, fa_v, acc, ra_xmm,
                                   gp_spill_area);
                    emit_sse_arith(&out->text, op, acc, bsrc, is_float);
                }
                if (dr < 0)
                    spill_if_needed_xmm(&out->text, inst->dst, acc, ra_xmm,
                                        gp_spill_area);
                else if (dr != acc)
                    emit_sse_mov_rr(&out->text, dr, acc);
                break;
            }

            case IR_FCMP: {
                if (value_is_ld(fn, inst->a) || value_is_ld(fn, inst->b)) {
                    /* long double comparison — matches GCC's fcomip sequence.
                     * fcomip computes st0-st1, sets flags, pops st0.  We always
                     * read with seta/setae/sete/setne and pick direction via
                     * load order (LT/LE load a first; GT/GE load b first): see
                     * GCC cmplt/cmpgt.  Zero RDX before (xor clobbers flags). */
                    int is_lt_le = (inst->is_unsigned == 0 || inst->is_unsigned == 1);
                    if (x87.depth > 0)
                        x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    emit_xor_rr(&out->text, REG_RDX);
                    if (is_lt_le) {
                        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->b, ld_off);
                    } else {
                        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->b, ld_off);
                        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off);
                    }
                    if (inst->is_unsigned >= 4) emit_xor_rr(&out->text, REG_RAX);
                    emit_x87_fcomip(&out->text);
                    emit_byte(&out->text, 0xDD); emit_byte(&out->text, 0xD8); /* fstp %st(0) */
                    x87_note_pop(&x87);
                    uint8_t cc;
                    switch (inst->is_unsigned) {
                    case 0: cc = 0x97; break; /* LT: a<b ↔ b>a → seta */
                    case 1: cc = 0x93; break; /* LE: a<=b ↔ b>=a → setae */
                    case 2: cc = 0x97; break; /* GT: a>b → seta */
                    case 3: cc = 0x93; break; /* GE: a>=b → setae */
                    case 4: cc = 0x94; break; /* EQ → sete */
                    default: cc = 0x95; break; /* NE → setne */
                    }
                    emit_setcc_r(&out->text, cc, REG_RDX);
                    /* Unordered (either operand NaN) sets ZF=PF=CF=1, which
                     * reads as equal.  The ordered relations already come out
                     * false there, but equality has to exclude PF explicitly:
                     * a == b is ZF && !PF, a != b is !ZF || PF. */
                    if (inst->is_unsigned == 4) {
                        emit_setcc_r(&out->text, 0x9B, REG_RAX); /* setnp */
                        emit_and_rr(&out->text, REG_RDX, REG_RAX);
                    } else if (inst->is_unsigned == 5) {
                        emit_setcc_r(&out->text, 0x9A, REG_RAX); /* setp */
                        emit_or_rr(&out->text, REG_RDX, REG_RAX);
                    }
                    int dr_gp = (ra && inst->dst >= 0 && inst->dst < ra->num_values)
                                ? ra->reg[inst->dst] : -1;
                    if (dr_gp >= 0 && dr_gp != REG_RDX)
                        emit_mov_rr(&out->text, dr_gp, REG_RDX);
                    spill_if_needed(&out->text, inst->dst,
                                    dr_gp >= 0 ? dr_gp : REG_RDX, ra);
                    break;
                }
                /* dst (int) = (a op b) ? 1 : 0, a/b float.  The comparison is
                 * encoded in inst->is_unsigned: 0=LT 1=LE 2=GT 3=GE 4=EQ
                 * 5=NE.  ucomi sets flags; setcc produces the 0/1 result. */
                int is_float = (inst->width == 4);
                ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm,
                               gp_spill_area);
                ensure_reg_xmm(&out->text, inst->b, XMM_SCRATCH1, ra_xmm,
                               gp_spill_area);
                /* Map the FCMP ordering to the matching setcc byte.  Only
                 * seta/setae read false when the compare is unordered (CF and
                 * ZF are both set then), so a<b and a<=b are evaluated as
                 * b>a and b>=a with the ucomi operands swapped rather than
                 * with setb/setbe, which NaN would satisfy. */
                uint8_t cc;
                int swap = 0;
                switch (inst->is_unsigned) {
                case 0: cc = 0x97; swap = 1; break; /* LT: a<b ↔ b>a → seta */
                case 1: cc = 0x93; swap = 1; break; /* LE: a<=b ↔ b>=a → setae */
                case 2: cc = 0x97; break; /* GT → seta */
                case 3: cc = 0x93; break; /* GE → setae */
                case 4: cc = 0x94; break; /* EQ → sete */
                default: cc = 0x95; break; /* NE → setne */
                }
                /* setcc needs RDX (a GP scratch not used by the SSE staging).
                 * Result is int (width 4); dr is a GP register.  Zero RDX BEFORE
                 * the compare: ucomi sets the flags, and setcc reads them — a
                 * post-compare xor would clobber ZF/CF and break the result. */
                emit_xor_rr(&out->text, REG_RDX);
                if (inst->is_unsigned >= 4) emit_xor_rr(&out->text, REG_RAX);
                if (swap)
                    emit_sse_ucomi(&out->text, XMM_SCRATCH1, XMM_SCRATCH0,
                                   is_float);
                else
                    emit_sse_ucomi(&out->text, XMM_SCRATCH0, XMM_SCRATCH1,
                                   is_float);
                emit_setcc_r(&out->text, cc, REG_RDX);
                /* Unordered (either operand NaN) sets ZF=PF=CF=1, which reads
                 * as equal.  The ordered relations already come out false
                 * there, but equality has to exclude PF explicitly: a == b is
                 * ZF && !PF, a != b is !ZF || PF. */
                if (inst->is_unsigned == 4) {
                    emit_setcc_r(&out->text, 0x9B, REG_RAX); /* setnp */
                    emit_and_rr(&out->text, REG_RDX, REG_RAX);
                } else if (inst->is_unsigned == 5) {
                    emit_setcc_r(&out->text, 0x9A, REG_RAX); /* setp */
                    emit_or_rr(&out->text, REG_RDX, REG_RAX);
                }
                if (dr >= 0 && dr != REG_RDX)
                    emit_mov_rr(&out->text, dr, REG_RDX);
                spill_if_needed(&out->text, inst->dst,
                                dr >= 0 ? dr : REG_RDX, ra);
                break;
            }

            case IR_SITOFP: {
                /* imm carries the source integer width and is_unsigned its
                 * signedness; inst->width is the destination float width. */
                int src_w = inst->imm ? (int)inst->imm : 4;
                int src_u = inst->is_unsigned;
                int dst_is_f = (inst->width == 4);
                if (value_is_ld(fn, inst->dst)) {
                    /* int→ld via fild.  If st0 already holds the other operand
                     * of an upcoming commutative FADD/FMUL with this result,
                     * push on top (gcc: fild; fldt x; faddp — we do the
                     * reverse order which is fine for add/mul). */
                    if (x87.depth >= X87_MAX_DEPTH)
                        x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                    int ah = gp_home(ra, inst->a);
                    int sr = (ah >= 0 && ah != REG_RSP) ? ah : REG_RAX;
                    if (sr != ah) ensure_reg(&out->text, inst->a, sr, ra);
                    emit_ld_from_gp_int_st0(&out->text, sr, inst->dst, ld_off,
                                            src_w, src_u);
                    x87_note_push(&x87, inst->dst);
                                        if (!(raw_uses && raw_uses[inst->dst] > 0)
                        && !x87_can_keep_st0(fn, skip_body, fused_skip, raw_uses,
                                             j, inst->dst))
                        x87_pop(&out->text, &x87, ld_off, fn, ssa_def);
                    break;
                }
                /* dst (float) = (float)a.  Load a into a GP scratch. */
                ensure_reg(&out->text, inst->a, REG_RAX, ra);
                if (src_u && src_w == 8) {
                    /* cvtsi2s is signed.  Above 2^63 convert u/2 (rounding
                     * the odd bit into it so no low bit is lost) and double
                     * the result. */
                    emit_test_rr(&out->text, REG_RAX);
                    size_t j_big = emit_jcc_rel32(&out->text, 0x88); /* js */
                    emit_sse_cvtsi2s(&out->text, XMM_SCRATCH0, REG_RAX, 1, dst_is_f);
                    size_t j_done = emit_jmp_rel32(&out->text);
                    patch_rel32(&out->text, j_big, out->text.len);
                    emit_mov_rr(&out->text, REG_RDX, REG_RAX);
                    emit_and_imm32(&out->text, REG_RDX, 1);
                    emit_shr_imm8(&out->text, REG_RAX, 1);
                    emit_or_rr(&out->text, REG_RAX, REG_RDX);
                    emit_sse_cvtsi2s(&out->text, XMM_SCRATCH0, REG_RAX, 1, dst_is_f);
                    emit_sse_arith(&out->text, 0x58 /* add */, XMM_SCRATCH0,
                                   XMM_SCRATCH0, dst_is_f);
                    patch_rel32(&out->text, j_done, out->text.len);
                } else {
                    if (src_u && src_w < 8)
                        mask_to_width(&out->text, REG_RAX, src_w, 1);
                    emit_sse_cvtsi2s(&out->text, XMM_SCRATCH0, REG_RAX,
                                      src_w == 8 || src_u, dst_is_f);
                }
                if (dr >= 0 && dr != XMM_SCRATCH0)
                    emit_sse_mov_rr(&out->text, dr, XMM_SCRATCH0);
                spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                    ra_xmm, gp_spill_area);
                break;
            }

            case IR_FPTOSI: {
                if (value_is_ld(fn, inst->a) && inst->is_unsigned
                    && inst->width == 8) {
                    /* long double→unsigned long.  fisttp is a signed store and
                     * yields the integer indefinite above 2^63, so split the
                     * range the same way the SSE path does.  2^63 is built as
                     * 2^62+2^62 because no immediate can hold it. */
                    int dr_gp = (ra && inst->dst >= 0 && inst->dst < ra->num_values)
                                ? ra->reg[inst->dst] : -1;
                    int dst_reg = (dr_gp >= 0) ? dr_gp : REG_RAX;
                    emit_sub_rsp_imm32(&out->text, 16);
                    emit_mov_imm64(&out->text, REG_RAX,
                                   (int64_t)0x4000000000000000LL);
                    emit_store_rsp_off(&out->text, REG_RAX, 0);
                    if (x87.depth > 0)
                        x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
                    emit_lea_rsp0(&out->text, REG_RCX);
                    emit_byte(&out->text, 0xDF);
                    emit_modrm(&out->text, 0, 5, REG_RCX & 7); /* fild qword */
                    emit_byte(&out->text, 0xD8); emit_byte(&out->text, 0xC0); /* fadd st0,st0 */
                    emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off); /* st0=a, st1=2^63 */
                    emit_byte(&out->text, 0xDB); emit_byte(&out->text, 0xF1); /* fcomi st0,st1 */
                    size_t j_small = emit_jcc_rel32(&out->text, 0x82); /* jb */
                    emit_byte(&out->text, 0xD8); emit_byte(&out->text, 0xE1); /* fsub st0,st1 */
                    emit_lea_rsp0(&out->text, REG_RCX);
                    emit_byte(&out->text, 0xDD);
                    emit_modrm(&out->text, 0, 1, REG_RCX & 7); /* fisttp qword */
                    emit_load_base_off(&out->text, dst_reg, REG_RCX, 0);
                    emit_mov_imm64(&out->text, REG_RDX,
                                   (int64_t)0x8000000000000000ULL);
                    emit_bitxor_rr(&out->text, dst_reg, REG_RDX);
                    size_t j_done = emit_jmp_rel32(&out->text);
                    patch_rel32(&out->text, j_small, out->text.len);
                    emit_lea_rsp0(&out->text, REG_RCX);
                    emit_byte(&out->text, 0xDD);
                    emit_modrm(&out->text, 0, 1, REG_RCX & 7); /* fisttp qword */
                    emit_load_base_off(&out->text, dst_reg, REG_RCX, 0);
                    patch_rel32(&out->text, j_done, out->text.len);
                    emit_byte(&out->text, 0xDD); emit_byte(&out->text, 0xD8); /* fstp st0 (drop 2^63) */
                    emit_add_rsp_imm32(&out->text, 16);
                    if (dr_gp >= 0 && dr_gp != dst_reg)
                        emit_mov_rr(&out->text, dr_gp, dst_reg);
                    spill_if_needed(&out->text, inst->dst, dst_reg, ra);
                    break;
                }
                if (value_is_ld(fn, inst->a)) {
                    /* long double→int.  Load ld a into st0, sub a small scratch
                     * on the stack, fisttp dword to it, read into a GP reg.  Uses
                     * 8 bytes below rsp (SysV red zone is safe here).  Clobbers
                     * RAX/RCX/RDX. */
                    {
    int __ix = x87_find(&x87, inst->a);
    if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
    else if (__ix < 0) {
        if (x87.depth >= X87_MAX_DEPTH)
            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off);
        x87_note_push(&x87, inst->a);
    }
}
                    x87_note_pop(&x87); /* fisttp will pop */
                    emit_sub_rsp_imm32(&out->text, 8);
                    /* lea rcx, [rsp] */
                    emit_byte(&out->text, 0x48); emit_byte(&out->text, 0x8D);
                    emit_modrm(&out->text, 0, REG_RCX & 7, 4);
                    emit_byte(&out->text, 0x24);
                    /* GCC: signed/narrow uses fisttp m32 (indefinite 0x80000000
                     * out of range); unsigned 32/64 uses m64 so 3e9L fits. */
                    int use64 = inst->is_unsigned ? (inst->width >= 4)
                                                  : (inst->width >= 8);
                    if (use64) {
                        emit_byte(&out->text, 0xDD);
                        emit_modrm(&out->text, 0, 1, REG_RCX & 7); /* fisttp m64 */
                    } else {
                        emit_byte(&out->text, 0xDB);
                        emit_modrm(&out->text, 0, 1, REG_RCX & 7); /* fisttp m32 */
                    }
                    int dr_gp = (ra && inst->dst >= 0 && inst->dst < ra->num_values)
                                ? ra->reg[inst->dst] : -1;
                    int dst_reg = (dr_gp >= 0) ? dr_gp : REG_RAX;
                    emit_rex_wrb(&out->text, use64 ? 1 : 0, dst_reg, REG_RSP);
                    emit_byte(&out->text, 0x8B);
                    emit_modrm(&out->text, 0, dst_reg & 7, 4);
                    emit_byte(&out->text, 0x24);
                    emit_add_rsp_imm32(&out->text, 8);
                    if (inst->width < 8)
                        mask_to_width(&out->text, dst_reg, inst->width,
                                      inst->is_unsigned);
                    if (dr_gp >= 0 && dr_gp != dst_reg)
                        emit_mov_rr(&out->text, dr_gp, dst_reg);
                    spill_if_needed(&out->text, inst->dst,
                                    dr_gp >= 0 ? dr_gp : REG_RAX, ra);
                    break;
                }
                /* dst (int) = (int)a, a = float.  The source float width is
                 * inst->imm (inst->width is the target int width).  Load a
                 * into XMM scratch, cvtsd2si/cvtss2si into a GP scratch. */
                ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm,
                               gp_spill_area);
                int src_float = (inst->imm == 4);
                if (inst->is_unsigned && inst->width == 8) {
                    /* unsigned long: cvttss/sd2si is a *signed* conversion and
                     * saturates to 0x8000000000000000 above 2^63, so split the
                     * range: below 2^63 convert directly, at or above it
                     * subtract 2^63, convert, and put the top bit back. */
                    int64_t bias = src_float ? (int64_t)0x5F000000
                                             : (int64_t)0x43E0000000000000LL;
                    emit_float_const(&out->text, XMM_SCRATCH1, bias);
                    emit_sse_ucomi(&out->text, XMM_SCRATCH0, XMM_SCRATCH1, src_float);
                    size_t j_big = emit_jcc_rel32(&out->text, 0x83); /* jae */
                    if (src_float)
                        emit_sse_cvtss2si(&out->text, REG_RAX, XMM_SCRATCH0, 1);
                    else
                        emit_sse_cvtsd2si(&out->text, REG_RAX, XMM_SCRATCH0, 1);
                    size_t j_done = emit_jmp_rel32(&out->text);
                    patch_rel32(&out->text, j_big, out->text.len);
                    emit_sse_arith(&out->text, 0x5C /* sub */, XMM_SCRATCH0,
                                   XMM_SCRATCH1, src_float);
                    if (src_float)
                        emit_sse_cvtss2si(&out->text, REG_RAX, XMM_SCRATCH0, 1);
                    else
                        emit_sse_cvtsd2si(&out->text, REG_RAX, XMM_SCRATCH0, 1);
                    emit_mov_imm64(&out->text, REG_RCX, (int64_t)0x8000000000000000ULL);
                    emit_bitxor_rr(&out->text, REG_RAX, REG_RCX);
                    patch_rel32(&out->text, j_done, out->text.len);
                } else {
                    /* GCC x86: signed (and narrow unsigned) float→int uses
                     * 32-bit cvtt*, which yields the integer indefinite
                     * 0x80000000 for out-of-range values.  Unsigned 32-bit
                     * uses a 64-bit convert so 3e9f survives. */
                    int to64 = inst->is_unsigned ? (inst->width >= 4)
                                                 : (inst->width >= 8);
                    if (src_float)
                        emit_sse_cvtss2si(&out->text, REG_RAX, XMM_SCRATCH0, to64);
                    else
                        emit_sse_cvtsd2si(&out->text, REG_RAX, XMM_SCRATCH0, to64);
                    mask_to_width(&out->text, REG_RAX, inst->width,
                                  inst->is_unsigned);
                }
                if (dr >= 0 && dr != REG_RAX)
                    emit_mov_rr(&out->text, dr, REG_RAX);
                spill_if_needed(&out->text, inst->dst,
                                dr >= 0 ? dr : REG_RAX, ra);
                break;
            }

            case IR_FPEXT: {
                if (value_is_ld(fn, inst->dst)) {
                    /* double (or float)→long double.  Load the SSE value into
                     * XMM scratch, store to dst's slot, fld qword/dword from
                     * the slot (pushes ld to st0), fstpt back to dst's slot.
                     * The store and the fld must agree on the source width:
                     * a float source occupies only the low 4 bytes. */
                    int src_is_f32 = value_width_of(fn, inst->a) == 4;
                    ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm,
                                   gp_spill_area);
                    emit_ld_addr(&out->text, REG_RCX, ld_off[inst->dst]);
                    emit_sse_store_via_ptr(&out->text, REG_RCX, XMM_SCRATCH0,
                                           src_is_f32);
                    /* fld dword/qword [rcx] */
                    emit_byte(&out->text, src_is_f32 ? 0xD9 : 0xDD);
                    emit_modrm(&out->text, 0, 0, REG_RCX & 7);
                    emit_x87_fstptRCX(&out->text); /* fstpt [rcx] */
                    break;
                }
                /* dst (double) = (double)(float)a.  Widen float→double. */
                ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm,
                               gp_spill_area);
                emit_sse_cvtss2sd(&out->text, XMM_SCRATCH0, XMM_SCRATCH0);
                if (dr >= 0 && dr != XMM_SCRATCH0)
                    emit_sse_mov_rr(&out->text, dr, XMM_SCRATCH0);
                spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                    ra_xmm, gp_spill_area);
                break;
            }

            case IR_FPTRUNC: {
                if (value_is_ld(fn, inst->a)) {
                    /* long double→double (or float).  fldt ld source slot into
                     * st0, fstp qword into the source slot's first 8 bytes (the
                     * source is consumed, so reusing it as scratch is safe),
                     * load into XMM scratch → dst home. */
                    int dst_is_f32 = inst->width == 4;
                    {
    int __ix = x87_find(&x87, inst->a);
    if (__ix > 0) x87_fxch_state(&out->text, &x87, __ix);
    else if (__ix < 0) {
        if (x87.depth >= X87_MAX_DEPTH)
            x87_flush_stack(&out->text, &x87, ld_off, fn, ssa_def);
        emit_ld_load_op(&out->text, out, fn, ssa_def, inst->a, ld_off);
        x87_note_push(&x87, inst->a);
    }
}
                    x87_note_pop(&x87); /* narrowing store pops */
                    emit_ld_addr(&out->text, REG_RCX, ld_off[inst->a]);
                    /* fstp dword/qword [rcx] — narrowing happens here, so the
                     * store size must match the destination's float width. */
                    emit_byte(&out->text, dst_is_f32 ? 0xD9 : 0xDD);
                    emit_modrm(&out->text, 0, 3, REG_RCX & 7);
                    emit_sse_load_via_ptr(&out->text, XMM_SCRATCH0, REG_RCX,
                                          dst_is_f32);
                    if (dr >= 0 && dr != XMM_SCRATCH0)
                        emit_sse_mov_rr(&out->text, dr, XMM_SCRATCH0);
                    spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                        ra_xmm, gp_spill_area);
                    break;
                }
                /* dst (float) = (float)(double)a.  Narrow double→float. */
                ensure_reg_xmm(&out->text, inst->a, XMM_SCRATCH0, ra_xmm,
                               gp_spill_area);
                emit_sse_cvtsd2ss(&out->text, XMM_SCRATCH0, XMM_SCRATCH0);
                if (dr >= 0 && dr != XMM_SCRATCH0)
                    emit_sse_mov_rr(&out->text, dr, XMM_SCRATCH0);
                spill_if_needed_xmm(&out->text, inst->dst, XMM_SCRATCH0,
                                    ra_xmm, gp_spill_area);
                break;
            }

            case IR_DBG_VALUE:
                /* Handled before the switch; produces no machine code. */
                break;

            } /* switch */
            if (leave_in_rax) {
                rax_holder = inst->dst;
                g_rax_holder = rax_holder;
            }
        } /* for insts */
        g_rax_holder = -1;

        /* Out-of-line x87 flush stubs for CBR exit edges that must not
         * disturb header fall-through residency. */
        for (int si = 0; si < nx87_stubs; si++) {
            X87FlushStub *st = &x87_stubs[si];
            size_t stub_off = out->text.len;
            patch_rel32(&out->text, st->patch_at, stub_off);
            X87State tmp = st->st;
            x87_flush_stack(&out->text, &tmp, ld_off, fn, ssa_def);
            int lab = st->target_lab;
            if (lab >= 0 && lab < nlabels
                && label_off[lab] != (size_t)-1
                && emit_jmp_short_to(&out->text, label_off[lab])) {
                /* short ok */
            } else {
                size_t p = emit_jmp_rel32(&out->text);
                size_t a = out->text.len;
                ADD_PATCH(p, lab, a);
            }
        }
        free(x87_stubs);
        x87_stubs = NULL;
        nx87_stubs = 0;

        /* Fallthrough guard: if the function body can fall off the end without
         * hitting a terminator (return or branch), append an epilogue + ret so
         * execution does not tumble into the next function.  This happens for
         * void functions with no explicit `return;` (e.g. `void f() {}`), and
         * for empty-bodied functions whose IR carries no instructions at all. */
        if (needs_ret && !fn->is_naked) {
            if (share_epi && epi_off == (size_t)-1)
                epi_off = out->text.len;
            emit_epilogue(&out->text, prologue_stack, cs_used, fn->has_dyn_alloca, omit_fp);
        }
        if (share_epi && n_epi_jmps > 0 && epi_off != (size_t)-1) {
            for (int k = 0; k < n_epi_jmps; k++)
                patch_rel32(&out->text, epi_jmps[k], epi_off);
        }
        free(epi_jmps);
        if (sw.active && sw_gate_ok) {
            /* Private stub for the pre-prologue gate only.  Do NOT retarget
             * label_off[early]: post-prologue jumps to the early label must
             * still use the full epilogue (pop CS).  Materialize the same
             * early-return constant the IR would have returned. */
            size_t early_off = out->text.len;
            if (sw.ret_kind == 0 || sw.ret_pre_eax) {
                /* void, or eax already holds the early const. */
            } else if (sw.ret_kind == 1) {
                if (sw.ret_imm == 0 && sw.ret_width <= 4) {
                    emit_byte(&out->text, 0x31); /* xor %eax,%eax */
                    emit_byte(&out->text, 0xC0);
                } else if (sw.ret_width <= 4
                           && sw.ret_imm == (int64_t)(int32_t)sw.ret_imm) {
                    emit_mov_imm32(&out->text, REG_RAX, (int32_t)sw.ret_imm);
                } else {
                    emit_mov_imm64(&out->text, REG_RAX, sw.ret_imm);
                }
            } else {
                /* Should not reach: detect refuses ret_kind < 0. */
                emit_byte(&out->text, 0x31);
                emit_byte(&out->text, 0xC0);
            }
            emit_byte(&out->text, 0xC3); /* ret */
            patch_rel32(&out->text, sw_jcc_patch, early_off);
        }
        /* naked: never inject a trailing ret; asm owns the exit. */

        if (want_debug && dbg_func_idx >= 0) {
            size_t fn_end_pc = out->text.len;
            emit_module_dbg_func_end(out, dbg_func_idx, fn_end_pc,
                                     prologue_end_pc);
            for (size_t di = 0; di < fn->num_dbg_vars; di++) {
                const IRDebugVar *idv = &fn->dbg_vars[di];
                DebugVar dv;
                memset(&dv, 0, sizeof(dv));
                dv.name = idv->name;
                dv.file = (char *)idv->loc.file;
                dv.line = idv->loc.line;
                dv.kind = idv->kind == IR_DBG_PARAM ? DBG_VAR_PARAM : DBG_VAR_LOCAL;
                dv.type_tag = ir_type_tag(idv->type_kind, idv->is_bool);
                dv.width = idv->width;
                dv.is_unsigned = idv->is_unsigned;
                dv.array_len = idv->array_len;
                dv.type_name = idv->struct_tag;
                dv.struct_size = idv->struct_size;
                if (idv->num_members > 0) {
                    dv.members = xmalloc((size_t)idv->num_members *
                                         sizeof(DebugMember));
                    dv.num_members = (size_t)idv->num_members;
                    for (int mi = 0; mi < idv->num_members; mi++) {
                        const IRDebugMember *im = &idv->members[mi];
                        DebugMember *dm = &dv.members[mi];
                        memset(dm, 0, sizeof(*dm));
                        dm->name = im->name;
                        dm->offset = im->offset;
                        dm->bit_width = im->bit_width;
                        dm->bit_offset = im->bit_offset;
                        dm->type_tag = ir_type_tag(im->type_kind, im->is_bool);
                        dm->width = im->width;
                        dm->is_unsigned = im->is_unsigned;
                    }
                }
                dv.alloca_ssa = idv->alloca_ssa;
                dv.param_idx = idv->param_idx;
                dv.entry_dwarf_reg = -1;
                dv.loc_kind = DBG_LOC_NONE;

                if (idv->alloca_ssa >= 0 && idv->alloca_ssa < fn->next_value_id
                    && alloca_off[idv->alloca_ssa] != 0) {
                    /* Still in memory (array, address-taken, or -O0). */
                    if (idv->kind == IR_DBG_PARAM && idv->param_idx >= 0
                        && idv->param_idx < nparams
                        && arrive_reg[idv->param_idx] >= 0) {
                        /* -O0: the parameter arrives in a register but is
                         * spilled to the stack slot during the prologue.
                         * A debugger can stop inside the prologue (before the
                         * spill), so emit a location list — register during
                         * the prologue, stack slot from prologue_end_pc on. */
                        int p = idv->param_idx;
                        int dreg = arrive_is_xmm[p] ? (17 + arrive_reg[p])
                                                     : reg_to_dwarf(arrive_reg[p]);
                        dbg_var_add_range(&dv, start_offset, prologue_end_pc,
                                          DBG_LOC_REG, 0, dreg, 0);
                        dbg_var_add_range(&dv, prologue_end_pc, fn_end_pc,
                                          DBG_LOC_FBREG,
                                          alloca_off[idv->alloca_ssa], -1, 0);
                    } else {
                        /* Arrives on the stack (or not a param): one stack
                         * slot for the whole lifetime. */
                        dv.loc_kind = DBG_LOC_FBREG;
                        dv.rbp_offset = alloca_off[idv->alloca_ssa];
                    }
                } else if (idv->const_len > 0 && idv->const_bytes) {
                    dv.loc_kind = DBG_LOC_IMPLICIT;
                    dv.implicit = idv->const_bytes;
                    dv.implicit_len = idv->const_len;
                } else if (idv->kind == IR_DBG_PARAM && idv->param_idx >= 0
                           && idv->param_idx < nparams) {
                    int p = idv->param_idx;
                    if (arrive_reg[p] < 0) {
                        dv.loc_kind = DBG_LOC_FBREG;
                        dv.rbp_offset = stack_off[p];
                        dv.entry_dwarf_reg = -1;
                    } else if (arrive_is_xmm[p]) {
                        dv.loc_kind = DBG_LOC_REG;
                        dv.dwarf_reg = 17 + arrive_reg[p];
                        dv.entry_dwarf_reg = dv.dwarf_reg;
                    } else {
                        dv.loc_kind = DBG_LOC_REG;
                        dv.dwarf_reg = reg_to_dwarf(arrive_reg[p]);
                        dv.entry_dwarf_reg = dv.dwarf_reg;
                    }
                }

                /* Promoted into SSA: the variable has no single home, so turn
                 * the markers left by mem2reg into a location list.  Each
                 * marker's location holds until the next marker for the same
                 * variable, or the end of the function.  A parameter starts
                 * out in its ABI arrival register, before any marker. */
                if (dv.loc_kind == DBG_LOC_REG && idv->kind == IR_DBG_PARAM) {
                    size_t first = fn_end_pc;
                    for (size_t k = 0; k < num_dbg_obs; k++) {
                        if (dbg_obs[k].var == (int)di) { first = dbg_obs[k].pc; break; }
                    }
                    if (first > start_offset && num_dbg_obs > 0)
                        dbg_var_add_range(&dv, start_offset, first, dv.loc_kind,
                                          dv.rbp_offset, dv.dwarf_reg, 0);
                }
                for (size_t k = 0; k < num_dbg_obs; k++) {
                    if (dbg_obs[k].var != (int)di) continue;
                    size_t end = fn_end_pc;
                    for (size_t k2 = k + 1; k2 < num_dbg_obs; k2++) {
                        if (dbg_obs[k2].var == (int)di) { end = dbg_obs[k2].pc; break; }
                    }
                    DebugLocKind lk;
                    int off, dreg;
                    int64_t cimm = 0;
                    if (dbg_obs[k].is_const) {
                        lk = DBG_LOC_CONST;
                        off = 0;
                        dreg = -1;
                        cimm = dbg_obs[k].const_imm;
                    } else if (dbg_obs[k].addr_slot >= 0
                        && dbg_obs[k].addr_slot < fn->next_value_id
                        && alloca_off[dbg_obs[k].addr_slot] != 0) {
                        lk = DBG_LOC_FBREG_VALUE;
                        off = alloca_off[dbg_obs[k].addr_slot];
                        dreg = -1;
                    } else if (dbg_obs[k].value >= 0 && dbg_obs[k].value < nvals_f
                               && ret_only[dbg_obs[k].value]
                               && ssa_def[dbg_obs[k].value] >= 0) {
                        /* leave_in_rax emits this def straight into RAX and
                         * ignores the allocator's home.  The marker sits
                         * after that instruction, so the value is in RAX. */
                        IROpcode dop = fn->insts.data[ssa_def[dbg_obs[k].value]].op;
                        if (dop == IR_ADD || dop == IR_SUB || dop == IR_BAND
                            || dop == IR_BOR || dop == IR_BXOR || dop == IR_MUL
                            || dop == IR_NEG || dop == IR_BNOT
                            || dop == IR_SHL || dop == IR_SHR || dop == IR_ROL
                            || dop == IR_EQ || dop == IR_NE
                            || dop == IR_LT || dop == IR_LE
                            || dop == IR_GT || dop == IR_GE) {
                            lk = DBG_LOC_REG;
                            off = 0;
                            dreg = reg_to_dwarf(REG_RAX);
                        } else {
                            value_home(fn, dbg_obs[k].value, gp_spill_area,
                                       ssa_def, alloca_off, &lk, &off, &dreg);
                        }
                    } else {
                        value_home(fn, dbg_obs[k].value, gp_spill_area,
                                   ssa_def, alloca_off, &lk, &off, &dreg);
                    }
                    dbg_var_add_range(&dv, dbg_obs[k].pc, end, lk, off, dreg, cimm);
                }
                emit_module_add_dbg_var(out, dbg_func_idx, &dv);
                free(dv.ranges);
                free(dv.members);
            }
        }
        free(dbg_obs);

        /* ---- Apply label patches ---- */
        for (size_t pi = 0; pi < num_patches; pi++) {
            Patch *p = &patches[pi];
            int plab = p->label;
            if (label_alias && plab >= 0 && plab < nlabels) {
                int guard = 0;
                while (label_alias[plab] >= 0 && guard++ < 8)
                    plab = label_alias[plab];
            }
            if (plab < 0 || plab >= nlabels ||
                label_off[plab] == (size_t)-1) {
                fprintf(stderr, "fakecc: unresolved label %d in codegen\n", p->label);
                exit(1);
            }
            int64_t rel = (int64_t)label_off[plab] - (int64_t)p->after_off;
            if (rel < INT32_MIN || rel > INT32_MAX) {
                fprintf(stderr, "fakecc: branch displacement out of range\n");
                exit(1);
            }
            int32_t rel32 = (int32_t)rel;
            memcpy(out->text.data + p->patch_off, &rel32, 4);
        }
        free(patches);
        free(x87_stubs);
        free(x87_loop_hdr);
        free(label_off);
        free(label_alias);
        free(alloca_off);
        free(ld_off);
        free(arrive_reg);
        free(arrive_is_xmm);
        free(stack_off);
        codegen_clear_def_count();
        free(ssa_def);
        free(skip_body);
        free(store_imm);
        free(mask_nop);
        free(mem_rmw);
        free(mem_rmw_imm);
        free(mem_rmw_gname);
        free(mem_rmw_idx);
        free(mem_rmw_sc);
        free(mem_rmw_disp);
        free(param_home_off);
        free(needed);
        free(carry_zero_hi);
        free(mul_hi_at);
        free(divmod_at);
        free(alu_ld_at);
        free(ptr_rmw_op);
        free(ptr_rmw_val);
        free(fused_cmp_at);
        free(fused_test_at);
        free(fused_test_ld);
        free(fused_test_mask);
        free(fused_test_flags_only);
        free(fused_inv_at);
        free(fused_cmp_mem);
        free(fused_cmp_mem_off);
        free(fused_ovf_at);
        free(alu_setcc_at);
        free(alu_cbr_at);
        free(alu_mem_off);
        free(alu_mem_side);
        free(call_store_off);
        free(call_store_w);
        free(call_cbr_rax);
        free(ret_only);
        free(cas_exp_rax);
        free(cas_old_rax);
        free(ovf_keep_flags);
        free(ovf_wrap_off);
        free(ovf_wrap_w);
        sib_remat_fn = NULL;
        sib_remat_def = NULL;
        sib_remat_alloca = NULL;
        sib_remat_skip = NULL;
        free(gep_last);
        free(arith_lea_base);
        free(arith_lea_idx);
        free(arith_lea_sc);
        free(arith_lea_disp);
        free(acc_lea_bxor_at);
        free(div_lea_rax);
        free(fused_skip);
        free(gaddr_lea_at_copy);
        free(carry_hi_at);
        free(carry_is_sub);

        size_t fn_size = out->text.len - start_offset;
        uint8_t binding = fn->is_static ? 0 /* STB_LOCAL */ : 1 /* STB_GLOBAL */;
        emit_module_add_symbol(out, fn->name, binding, 2 /* STT_FUNC */,
                               (uint16_t)SECT_TEXT, start_offset, fn_size);
        if (target_current()->os == TOS_WINDOWS && fn_size > 0) {
            EmitWinUnwind wu;
            memset(&wu, 0, sizeof wu);
            wu.begin = start_offset;
            wu.end = start_offset + fn_size;
            wu.after_push_rbp = after_push_rbp_pc;
            wu.after_set_fp = after_mov_rbp_pc;
            wu.after_prolog = after_sub_rsp_pc;
            wu.stack_alloc = (uint32_t)(stack_size > 0 ? stack_size : 0);
            memcpy(wu.pushed, win_pushed, sizeof wu.pushed);
            emit_module_add_win_unwind(out, &wu);
        }
        if (fn->is_constructor) {
            int fsym = emit_module_find_symbol(out, fn->name);
            size_t slot = out->init_array.len;
            uint64_t z = 0;
            buffer_append(&out->init_array, (const char *)&z, 8);
            emit_module_add_data_reloc(out, slot, R_X86_64_64, fsym, 0);
            out->data_relocs[out->num_data_relocs - 1].shndx = SECT_INIT_ARRAY;
            size_t n = out->init_array.len / 8;
            out->init_prio = realloc(out->init_prio, n * sizeof(int));
            if (!out->init_prio) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
            out->init_prio[n - 1] = fn->ctor_prio ? fn->ctor_prio : INIT_PRIO_DEFAULT;
        }
        if (fn->is_destructor) {
            int fsym = emit_module_find_symbol(out, fn->name);
            size_t slot = out->fini_array.len;
            uint64_t z = 0;
            buffer_append(&out->fini_array, (const char *)&z, 8);
            emit_module_add_data_reloc(out, slot, R_X86_64_64, fsym, 0);
            out->data_relocs[out->num_data_relocs - 1].shndx = SECT_FINI_ARRAY;
            size_t n = out->fini_array.len / 8;
            out->fini_prio = realloc(out->fini_prio, n * sizeof(int));
            if (!out->fini_prio) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
            out->fini_prio[n - 1] = fn->dtor_prio ? fn->dtor_prio : INIT_PRIO_DEFAULT;
        }
    }

    /* Pointer slots that must hold the address of another global or function
     * become R_X86_64_64 relocations in .rela.data. This runs after all globals
     * and functions are emitted so both are present in the symbol table. */
    for (size_t gi = 0; gi < ir->globals.len; gi++) {
        const IRGlobal *g = &ir->globals.data[gi];
        for (int fi = 0; fi < g->num_fixups; fi++) {
            int tsym = emit_module_find_symbol(out, g->fixups[fi].sym);
            if (tsym < 0)
                tsym = emit_module_add_undefined(out, g->fixups[fi].sym);
            emit_module_add_data_reloc(out, global_off[gi] + g->fixups[fi].offset,
                                       R_X86_64_64, tsym, g->fixups[fi].addend);
            out->data_relocs[out->num_data_relocs - 1].shndx = global_shndx[gi];
        }
    }
    free(global_off);
    free(global_shndx);

    /* ---- Resolve cross-function call patches ---- */
    for (size_t pi = 0; pi < num_call_patches; pi++) {
        CallPatch *cp = &call_patches[pi];
        /* Look up the callee among DEFINED symbols in this module.  A match
         * against an undefined symbol (forward declaration) must NOT resolve
         * here — it needs a relocation so the linker can bind it across TUs. */
        size_t target = (size_t)-1;
        for (size_t si = 0; si < out->num_syms; si++) {
            if (out->syms[si].name && strcmp(out->syms[si].name, cp->callee) == 0
                && out->syms[si].shndx != SECT_UNDEF) {
                target = out->syms[si].value;
                break;
            }
        }
        if (target == (size_t)-1) {
            /* Not a defined function — external (`extern`) call.  Record a
             * PLT32 relocation targeting the (undefined) symbol; the linker
             * resolves it to the symbol's address or a PLT entry. */
            int esym = emit_module_find_symbol(out, cp->callee);
            if (esym < 0)
                esym = emit_module_add_undefined(out, cp->callee);
            emit_module_add_reloc(out, cp->patch_off, R_X86_64_PLT32, esym, -4);
            free(cp->callee);
            continue;
        }
        int64_t rel = (int64_t)target - (int64_t)cp->after_off;
        if (rel < INT32_MIN || rel > INT32_MAX) {
            fprintf(stderr, "fakecc: call displacement out of range\n");
            exit(1);
        }
        int32_t rel32 = (int32_t)rel;
        memcpy(out->text.data + cp->patch_off, &rel32, 4);
        free(cp->callee);
    }
    free(call_patches);

    /* ---- Resolve function-address load patches ---- */
    for (size_t pi = 0; pi < num_fnaddr_patches; pi++) {
        FnAddrPatch *fp = &fnaddr_patches[pi];
        /* Look up the function in the symbol table. */
        size_t target = (size_t)-1;
        for (size_t si = 0; si < out->num_syms; si++) {
            if (out->syms[si].name && strcmp(out->syms[si].name, fp->fn_name) == 0
                && out->syms[si].shndx != SECT_UNDEF) {
                target = out->syms[si].value;
                break;
            }
        }
        if (target == (size_t)-1) {
            /* External function address — record a PC32 relocation targeting
             * the undefined symbol; the linker resolves it. */
            int esym = emit_module_find_symbol(out, fp->fn_name);
            if (esym < 0)
                esym = emit_module_add_undefined(out, fp->fn_name);
            emit_module_add_reloc(out, fp->patch_off, R_X86_64_PC32, esym, -4);
            free(fp->fn_name);
            continue;
        }
        /* lea r, [rip+disp32]: disp32 = target - (rip_next) where both are
         * absolute addresses.  target = ELF_BASE + symbol value;
         * rip_next = ELF_BASE + patch_off + 4.  The ELF_BASE cancels: */
        int64_t rel = (int64_t)target - (int64_t)(fp->patch_off + 4);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            fprintf(stderr, "fakecc: function address displacement out of range\n");
            exit(1);
        }
        int32_t rel32 = (int32_t)rel;
        memcpy(out->text.data + fp->patch_off, &rel32, 4);
        free(fp->fn_name);
    }
    free(fnaddr_patches);

    /* ---- Resolve module aliases (variables and functions) ---- */
    for (size_t ai = 0; ai < ir->aliases.len; ai++) {
        const IRAlias *al = &ir->aliases.data[ai];
        int tsym = emit_module_find_symbol(out, al->target);
        if (tsym >= 0) {
            EmitSymbol target_sym = out->syms[tsym];
            int existing = emit_module_find_symbol(out, al->name);
            if (existing >= 0 && out->syms[existing].shndx == SECT_UNDEF) {
                out->syms[existing].binding = al->is_static ? 0 : 1;
                out->syms[existing].type = target_sym.type;
                out->syms[existing].shndx = target_sym.shndx;
                out->syms[existing].value = target_sym.value;
                out->syms[existing].size = target_sym.size;
            } else {
                emit_module_add_symbol(out, al->name, al->is_static ? 0 : 1,
                                       target_sym.type, target_sym.shndx,
                                       target_sym.value, target_sym.size);
            }
        }
    }
}
