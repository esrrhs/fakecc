#include "fakecc/regalloc.h"
#include "fakecc/opt.h"
#include "fakecc/reg_arm64.h"
#include "fakecc/target.h"
#include "fakecc/cfg.h"
#include "fakecc/domtree.h"
#include "fakecc/predict.h"
#include "fakecc/common.h"
#include "fakecc/ast.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ir_op_with_overflow(op) ((op) == IR_ADDO || (op) == IR_SUBO || (op) == IR_MULO)

/* ================================================================== */
/* Register-class selection per compilation target                     */
/*                                                                      */
/* The allocation algorithm below is architecture neutral; only the     */
/* register file descriptors and class membership policies differ.      */
/* ================================================================== */

typedef RaRegClass RegClass;

/* Reserves R11 when the current function calls va_arg so the inline va_arg
 * sequence cannot clobber a mem2reg-promoted pointer. */
static int ra_reserve_va_scratch = 0;

/* Enables -O1 register set (adds R14/R15 on x86-64) and -O1 heuristics. */
static int ra_o1_mode = 0;
static int ra_o2_mode = 0;
/* -fira-share-spill-slots override: -1 = default (O1+), 0 = off, 1 = on. */
static int g_opt_ira_share_spill_slots_override = -1;
static int g_opt_ira_share_save_slots_override = -1;
static const IRModule *ra_module = NULL;
static const char **ra_callee_names;
static const uint32_t *ra_callee_gp_masks;
static const uint32_t *ra_callee_xmm_masks;
static int ra_callee_count;
static int value_is_float_class(const IRFunction *fn, int v);

void ra_set_reserve_va_scratch(int on) {
    ra_reserve_va_scratch = on ? 1 : 0;
}

void ra_set_o1_mode(int on) {
    ra_o1_mode = on ? 1 : 0;
}

void ra_set_o2_mode(int on) {
    ra_o2_mode = on ? 1 : 0;
}

void opt_set_ira_share_spill_slots(int mode) {
    g_opt_ira_share_spill_slots_override = (mode < 0) ? -1 : (mode ? 1 : 0);
}

int opt_ira_share_spill_slots_enabled(void) {
    if (g_opt_ira_share_spill_slots_override >= 0)
        return g_opt_ira_share_spill_slots_override;
    return ra_o1_mode;
}

void opt_set_ira_share_save_slots(int mode) {
    g_opt_ira_share_save_slots_override = (mode < 0) ? -1 : (mode ? 1 : 0);
}

int opt_ira_share_save_slots_enabled(void) {
    if (g_opt_ira_share_save_slots_override >= 0)
        return g_opt_ira_share_save_slots_override;
    return ra_o1_mode;
}

void ra_set_module(const IRModule *ir) {
    ra_module = ir;
}

/* Name -> first global index (+1), rebuilt when the module's global table
 * storage or length changes.  Register allocation asks this per global
 * address, so scanning the whole global table made it quadratic in modules
 * with many globals. */
static const void *g_ra_gnm_data;
static size_t g_ra_gnm_len;
static const IRModule *g_ra_gnm_ir;
static int *g_ra_gnm_ht;
static size_t g_ra_gnm_cap;

static uint32_t ra_gnm_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h;
}

static int ra_gaddr_local(const char *name) {
    if (!ra_module || !name) return 0;
    const IRModule *ir = ra_module;
    if (!g_ra_gnm_ht || g_ra_gnm_ir != ir
        || g_ra_gnm_data != (const void *)ir->globals.data
        || g_ra_gnm_len != ir->globals.len) {
        size_t cap = 16;
        while (cap < (ir->globals.len + 1) * 2) cap <<= 1;
        if (cap > g_ra_gnm_cap) {
            free(g_ra_gnm_ht);
            g_ra_gnm_ht = xmalloc(cap * sizeof(int));
            g_ra_gnm_cap = cap;
        }
        memset(g_ra_gnm_ht, 0, g_ra_gnm_cap * sizeof(int));
        size_t mask = g_ra_gnm_cap - 1;
        for (size_t i = 0; i < ir->globals.len; i++) {
            const char *nm = ir->globals.data[i].name;
            if (!nm) continue;
            size_t slot = ra_gnm_hash(nm) & mask;
            while (g_ra_gnm_ht[slot] != 0) {
                const char *kn = ir->globals.data[g_ra_gnm_ht[slot] - 1].name;
                if (kn && strcmp(kn, nm) == 0) break;
                slot = (slot + 1) & mask;
            }
            if (g_ra_gnm_ht[slot] == 0)
                g_ra_gnm_ht[slot] = (int)i + 1;
        }
        g_ra_gnm_ir = ir;
        g_ra_gnm_data = (const void *)ir->globals.data;
        g_ra_gnm_len = ir->globals.len;
    }
    size_t mask = g_ra_gnm_cap - 1;
    size_t slot = ra_gnm_hash(name) & mask;
    while (g_ra_gnm_ht[slot] != 0) {
        const IRGlobal *g = &ir->globals.data[g_ra_gnm_ht[slot] - 1];
        if (g->name && strcmp(g->name, name) == 0)
            return !g->is_tls;
        slot = (slot + 1) & mask;
    }
    return 0;
}

void ra_set_callee_clobbers(const char **names, const uint32_t *gp_masks,
                            const uint32_t *xmm_masks, int count) {
    ra_callee_names = names;
    ra_callee_gp_masks = gp_masks;
    ra_callee_xmm_masks = xmm_masks;
    ra_callee_count = count > 0 ? count : 0;
}

/* These calls are lowered inline by codegen rather than emitted as ABI calls.
 * Once R11 is reserved for va_arg-using functions, the scalar va_* paths only
 * clobber non-allocatable staging registers.  Avoid treating them like an
 * external call: doing so needlessly forces every loop-carried value into a
 * callee-saved register. */
static unsigned ra_inline_builtin_clobbers(const IRInst *inst,
                                           const RegClass *cls,
                                           int float_class) {
    if (!ra_o2_mode || !inst || inst->op != IR_CALL || !inst->call_name)
        return cls->caller_saved;
    if (strcmp(inst->call_name, "__fcc_va_gp_base") == 0
        || strcmp(inst->call_name, "__fcc_va_fp_base") == 0
        || strcmp(inst->call_name, "__fcc_va_ov_ptr") == 0
        || strcmp(inst->call_name, "__fcc_va_rs_ptr") == 0)
        return 0;
    if (strcmp(inst->call_name, "va_start") != 0
        && strcmp(inst->call_name, "va_arg") != 0
        && strcmp(inst->call_name, "va_end") != 0)
        return cls->caller_saved;
    if (strcmp(inst->call_name, "va_start") == 0
        || strcmp(inst->call_name, "va_end") == 0)
        return 0;
    if (float_class) {
        /* va_arg loads scalar/vector results through XMM0. */
        if (!inst->is_float && !(inst->float_imm & 0x10))
            return 0;
        for (int i = 0; i < cls->nregs; i++)
            if (cls->regs[i] == 0) return 1u << i; /* XMM0 */
        return 0;
    }
    /* Aggregate va_arg uses RSI as its copy destination/temporary. */
    if (inst->imm > 0 && !inst->is_float) {
        for (int i = 0; i < cls->nregs; i++)
            if (cls->regs[i] == REG_RSI) return 1u << i;
    }
    return 0;
}

static int ra_lookup_callee(const IRInst *inst, uint32_t *gp_mask,
                            uint32_t *xmm_mask) {
    if (!ra_o2_mode || !inst || inst->op != IR_CALL || !inst->call_name)
        return 0;
    for (int i = 0; i < ra_callee_count; i++) {
        if (ra_callee_names[i] && strcmp(ra_callee_names[i], inst->call_name) == 0) {
            if (gp_mask) *gp_mask = ra_callee_gp_masks[i];
            if (xmm_mask) *xmm_mask = ra_callee_xmm_masks[i];
            return 1;
        }
    }
    return 0;
}

/* Map a physical-register bitset onto allocator color bits.
 * Written as a separate bit-test helper plus an unconditional OR of a
 * precomputed color bit: Stage0 previously miscompiled the fused form
 *   if (mask & (1u << r)) out |= 1u << i;
 * into a (mask >> r) check whose result was overwritten, then a cmov on
 * (1u << i) & 1 — so every matching phys reg collapsed to color 0.  That
 * made IPA call-arg clobbers forbid RSI instead of RDI and let loop
 * accumulators live in edi across calls (selfhost -O2 reorder bug). */
static int ra_phys_bit_set(uint32_t mask, int r) {
    if (r < 0 || r >= 32) return 0;
    return (int)((mask >> (unsigned)r) & 1u);
}

static unsigned ra_physical_mask_to_colors(const RegClass *cls, uint32_t mask) {
    unsigned out = 0;
    for (int i = 0; i < cls->nregs; i++) {
        unsigned color_bit = 1u << (unsigned)i;
        if (ra_phys_bit_set(mask, cls->regs[i]))
            out |= color_bit;
    }
    return out;
}


static unsigned ra_call_arg_clobbers(const IRFunction *fn, const IRInst *inst,
                                     const RegClass *cls, int float_class,
                                     int over) {
    static const int gp_args[] = {
        REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9
    };
    int gp = 0, xmm = 0;
    unsigned mask = 0;
    if (!inst->call_args) return 0;
    for (int k = 0; k < inst->call_nargs; k++) {
        IRValue av = inst->call_args[k];
        if (inst->call_arg_on_stack && inst->call_arg_on_stack[k]) continue;
        if (inst->call_arg_nbytes && inst->call_arg_nbytes[k] > 0) continue;
        int is_xmm = av >= 0 && value_is_float_class(fn, av);
        if (is_xmm) {
            if (float_class && xmm < 8 && av != over)
                mask |= ra_physical_mask_to_colors(cls, 1u << xmm);
            xmm++;
        } else {
            if (!float_class && gp < 6 && av != over)
                mask |= ra_physical_mask_to_colors(cls, 1u << gp_args[gp]);
            gp++;
        }
    }
    return mask;
}

static unsigned ra_call_clobbers(const IRFunction *fn, const IRInst *inst,
                                 const RegClass *cls, int float_class,
                                 int over) {
    if (inst->call_name
        && (strcmp(inst->call_name, "va_start") == 0
            || strcmp(inst->call_name, "va_arg") == 0
            || strcmp(inst->call_name, "va_end") == 0
            || strcmp(inst->call_name, "__fcc_va_gp_base") == 0
            || strcmp(inst->call_name, "__fcc_va_fp_base") == 0
            || strcmp(inst->call_name, "__fcc_va_ov_ptr") == 0
            || strcmp(inst->call_name, "__fcc_va_rs_ptr") == 0)) {
        return ra_inline_builtin_clobbers(inst, cls, float_class);
    }
    uint32_t gp_mask = 0, xmm_mask = 0;
    if (ra_lookup_callee(inst, &gp_mask, &xmm_mask)) {
        unsigned mask = ra_physical_mask_to_colors(
            cls, float_class ? xmm_mask : gp_mask);
        mask |= ra_call_arg_clobbers(fn, inst, cls, float_class, over);
        return mask;
    }
    return cls->caller_saved;
}

/* x86-64 SysV classes:
 *   -O0 GP = historical 9-register set in regalloc.h
 *   -O1 GP = 11 registers (adds callee-saved R14/R15); drops R11 only when
 *            ra_reserve_va_scratch is set for a va_arg-using function.
 *   XMM    = xmm0..xmm13, width 32 (YMM) or 64 (ZMM with -mavx512f). */
static const RaRegClasses *ra_classes_x86(void) {
    static const int GP_NO_R11[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10,
        REG_RBX, REG_R12, REG_R13
    };
    static const int GP_O1[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10, REG_R11,
        REG_RBX, REG_R12, REG_R13, REG_R14, REG_R15
    };
    static const int GP_O1_NO_R11[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10,
        REG_RBX, REG_R12, REG_R13, REG_R14, REG_R15
    };
    static RaRegClasses c = {
        .gp = {
            ALLOCATABLE_REGS,
            REG_ALLOCATABLE,
            GP_CALLER_SAVED_MASK,
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,   /* updated to 64 when -mavx512f is in effect */
            1,    /* width-16 floats are x87 long doubles, not XMM */
        },
    };
    static RaRegClasses c_no_r11 = {
        .gp = {
            GP_NO_R11,
            8,
            0x1Fu, /* RSI/RDI/R8/R9/R10 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            1,
        },
    };
    static RaRegClasses c_o1 = {
        .gp = {
            GP_O1,
            11,
            0x3Fu, /* RSI/RDI/R8/R9/R10/R11 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            1,
        },
    };
    static RaRegClasses c_o1_no_r11 = {
        .gp = {
            GP_O1_NO_R11,
            10,
            0x1Fu, /* RSI/RDI/R8/R9/R10 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            1,
        },
    };
    int spill = host_has_avx512f() ? 64 : 32;
    c.simd.spill_bytes = spill;
    c_no_r11.simd.spill_bytes = spill;
    c_o1.simd.spill_bytes = spill;
    c_o1_no_r11.simd.spill_bytes = spill;
    if (ra_o1_mode)
        return ra_reserve_va_scratch ? &c_o1_no_r11 : &c_o1;
    return ra_reserve_va_scratch ? &c_no_r11 : &c;
}

static const RaRegClasses *ra_classes_win64(void) {
    static const int GP_NO_R11[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10,
        REG_RBX, REG_R12, REG_R13
    };
    static const int GP_O1[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10, REG_R11,
        REG_RBX, REG_R12, REG_R13, REG_R14, REG_R15
    };
    static const int GP_O1_NO_R11[] = {
        REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10,
        REG_RBX, REG_R12, REG_R13, REG_R14, REG_R15
    };
    static RaRegClasses c = {
        .gp = {
            ALLOCATABLE_REGS,
            REG_ALLOCATABLE,
            0x3Cu, /* caller-saved: R8, R9, R10, R11; callee-saved: RSI, RDI, RBX, R12, R13 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            0,
        },
    };
    static RaRegClasses c_no_r11 = {
        .gp = {
            GP_NO_R11,
            8,
            0x1Cu, /* caller-saved: R8, R9, R10 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            0,
        },
    };
    static RaRegClasses c_o1 = {
        .gp = {
            GP_O1,
            11,
            0x3Cu, /* caller-saved: R8, R9, R10, R11 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            0,
        },
    };
    static RaRegClasses c_o1_no_r11 = {
        .gp = {
            GP_O1_NO_R11,
            10,
            0x1Cu, /* caller-saved: R8, R9, R10 */
            8,
            0,
        },
        .simd = {
            XMM_ALLOCATABLE_REGS,
            REG_XMM_ALLOCATABLE,
            XMM_CALLER_SAVED_MASK,
            32,
            0,
        },
    };
    int spill = host_has_avx512f() ? 64 : 32;
    c.simd.spill_bytes = spill;
    c_no_r11.simd.spill_bytes = spill;
    c_o1.simd.spill_bytes = spill;
    c_o1_no_r11.simd.spill_bytes = spill;
    if (ra_o1_mode)
        return ra_reserve_va_scratch ? &c_o1_no_r11 : &c_o1;
    return ra_reserve_va_scratch ? &c_no_r11 : &c;
}

const RaRegClasses *ra_classes_current(void) {
    if (target_current()->arch == TARGET_ARCH_ARM64)
        return ra_classes_arm64();
    if (target_current()->os == TOS_WINDOWS)
        return ra_classes_win64();
    return ra_classes_x86();
}

/* True if SSA value `v` belongs to the float class in this function.
 * When the function has no per-value float metadata (value_is_float is
 * NULL or value_meta_cap is 0 — e.g. IR hand-built by tests) every value
 * is treated as GP-class. */
static int value_is_float_class(const IRFunction *fn, int v) {
    if (v < 0) return 0;
    if (!fn->value_is_float || fn->value_meta_cap <= 0) return 0;
    if (v >= fn->value_meta_cap) return 0;
    int cls = fn->value_is_float[v];
    if (cls == 2 && target_current()->arch == TARGET_ARCH_ARM64)
        return 0;
    return cls;
}

/* True if SSA value `v` is a long double (TY_FLOAT width 16).  Long doubles
 * live in x87 st0 / 16-byte stack slots, NOT in the XMM register file, so
 * they must be excluded from the XMM regalloc class (they are also excluded
 * from GP, since they are float-class). */
static int value_is_ld(const IRFunction *fn, int v) {
    if (!value_is_float_class(fn, v)) return 0;
    if (!fn->value_width || fn->value_meta_cap <= 0) return 0;
    if (v >= fn->value_meta_cap) return 0;
    /* 4 = 16-byte SSE vector (one XMM, SSE+SSEUP).  Not x87 long double. */
    if (fn->value_is_float[v] == 4) return 0;
    return fn->value_width[v] == 16;
}

/* Pinned IR_ALLOCA destinations already have a frame home assigned later
 * via alloca_off.  IR_ALLOCA isel is a no-op and never reads or writes the
 * RA color or spill slot; collect_callee_saved already ignores these
 * homes.  Leaving them in the GP class still allocates unused spill slots
 * and can steal caller-saved colors from real SSA temps. */
static char *ra_pinned_alloca_skip;
static int ra_pinned_alloca_nv;

static int ra_imm_fits_i32(int64_t v) {
    return v >= -2147483648LL && v <= 2147483647LL;
}

static void ra_set_pinned_alloca_skip(const IRFunction *fn) {
    int nv = fn && fn->next_value_id > 0 ? fn->next_value_id : 0;
    free(ra_pinned_alloca_skip);
    ra_pinned_alloca_skip = NULL;
    ra_pinned_alloca_nv = nv;
    if (nv <= 0 || !fn) return;
    ra_pinned_alloca_skip = xmalloc((size_t)nv);
    memset(ra_pinned_alloca_skip, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->alloca_bytes > 0
            && in->dst >= 0 && in->dst < nv)
            ra_pinned_alloca_skip[in->dst] = 1;
    }

    /* At -O1 on x86-64, skip single-def integer IR_CONSTs whose every use is
     * guaranteed to be folded as an immediate operand by codegen (alu_folds_imm).
     * Otherwise they occupy GP registers across loops even though codegen never
     * materializes them. */
    if (ra_o1_mode && target_current()->arch == TARGET_ARCH_X86_64) {
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        char *cand = xmalloc((size_t)nv);
        memset(def_cnt, 0, (size_t)nv * sizeof(int));
        memset(cand, 0, (size_t)nv);
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            int is_vec = (in->op >= IR_VADD && in->op <= IR_VNARROW);
            if (in->dst >= 0 && in->dst < nv && !is_vec)
                def_cnt[in->dst]++;
            if (in->op == IR_CALL) {
                if (in->b >= 0 && in->b < nv) def_cnt[in->b]++;
                if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
                if (in->d >= 0 && in->d < nv) def_cnt[in->d]++;
            } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv) {
                def_cnt[in->c]++;
            }
            if (in->op == IR_CONST && !in->is_float
                && in->dst >= 0 && in->dst < nv
                && !value_is_float_class(fn, in->dst)
                && ra_imm_fits_i32(in->imm)) {
                cand[in->dst] = 1;
                cval[in->dst] = in->imm;
            }
        }
        for (int v = 0; v < nv; v++) {
            if (cand[v] && def_cnt[v] != 1) cand[v] = 0;
        }
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE
                || in->op == IR_ADDR)
                continue;
            int a_ok = 0, b_ok = 0;
            if (!in->is_float) {
                switch (in->op) {
                case IR_ADD: case IR_BAND: case IR_BOR: case IR_BXOR:
                    /* Only fold if not both operands are candidate consts. */
                    if (!(in->a >= 0 && in->a < nv && cand[in->a]
                          && in->b >= 0 && in->b < nv && cand[in->b])) {
                        a_ok = 1; b_ok = 1;
                    }
                    break;
                case IR_MUL: {
                    int next_umulh = (i + 1 < fn->insts.len
                                      && fn->insts.data[i + 1].op == IR_UMULH);
                    if (!next_umulh
                        && !(in->a >= 0 && in->a < nv && cand[in->a]
                             && in->b >= 0 && in->b < nv && cand[in->b])) {
                        a_ok = 1; b_ok = 1;
                    }
                    break;
                }
                case IR_SUB:
                case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
                    b_ok = 1;
                    break;
                case IR_STORE: case IR_STORE_PTR:
                    /* Stored value → movl $imm (codegen store_imm). */
                    b_ok = 1;
                    break;
                case IR_SHL: case IR_SHR: case IR_ROL:
                    if (in->b >= 0 && in->b < nv && cand[in->b]
                        && cval[in->b] >= 0 && cval[in->b] < 64)
                        b_ok = 1;
                    break;
                case IR_DIV: case IR_MOD:
                    if (in->b >= 0 && in->b < nv && cand[in->b]) {
                        int64_t dv = cval[in->b];
                        if (!in->is_unsigned && (in->width == 4 || in->width == 8)
                            && dv >= 2 && dv <= 0x40000000LL
                            && (((uint64_t)dv & ((uint64_t)dv - 1)) == 0))
                            b_ok = 1;
                        else if (in->width == 4 && dv >= 3 && dv <= 0x7fffffffLL
                                 && (((uint64_t)dv & ((uint64_t)dv - 1)) != 0))
                            b_ok = 1;
                    }
                    break;
                default:
                    break;
                }
            }
            if (in->a >= 0 && in->a < nv && !a_ok) cand[in->a] = 0;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < nv && !b_ok)
                cand[in->b] = 0;
            if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2) {
                if (in->c >= 0 && in->c < nv) cand[in->c] = 0;
                if (in->op == IR_RETURN && in->d >= 0 && in->d < nv) cand[in->d] = 0;
            }
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                    cand[in->call_callee] = 0;
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue av = in->call_args[k];
                    if (av < 0 || av >= nv) continue;
                    /* Keep i32 CONST candidates: ensure_reg remats mov $imm
                     * into the ABI arg register at the call. */
                    if (cand[av]) continue;
                    cand[av] = 0;
                }
            }
        }
        for (int v = 0; v < nv; v++) {
            if (cand[v]) ra_pinned_alloca_skip[v] = 1;
        }
        free(def_cnt);
        free(cval);
        free(cand);

        /* Skip single-def IR_GADDRs that codegen never needs in a GP register:
         * (1) used only as GP call register args (codegen remats lea symb(%rip)
         *     into the ABI arg register), OR
         * (2) local non-TLS IR_GADDRs on non-PE x86-64 used only as addressing
         *     bases (IR_LOAD_PTR/IR_STORE_PTR pointer or IR_ADD base/index, or
         *     call register args): codegen folds them into symb(%rip)/symb(%idx)
         *     and remat[v]=2 rematerializes lea symb(%rip) if any use needs it. */
        {
            int *def_cnt2 = xmalloc((size_t)nv * sizeof(int));
            char *g_cand = xmalloc((size_t)nv);
            char *g_local = xmalloc((size_t)nv);
            char *g_used = xmalloc((size_t)nv);
            int non_pe = (target_current()->objfmt != TARGET_OBJFMT_PE);
            memset(def_cnt2, 0, (size_t)nv * sizeof(int));
            memset(g_cand, 0, (size_t)nv);
            memset(g_local, 0, (size_t)nv);
            memset(g_used, 0, (size_t)nv);
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->dst >= 0 && in->dst < nv)
                    def_cnt2[in->dst]++;
                /* IR_GADDR only: TLS has no ensure_reg remat recipe, so a
                 * pinned TLS value read outside the call-arg placer
                 * (e.g. inlined builtin copies) would be garbage. */
                if (in->op == IR_GADDR
                    && in->dst >= 0 && in->dst < nv
                    && !value_is_float_class(fn, in->dst)) {
                    g_cand[in->dst] = 1;
                    if (non_pe && ra_gaddr_local(in->call_name))
                        g_local[in->dst] = 1;
                }
            }
            for (int v = 0; v < nv; v++) {
                if (g_cand[v] && def_cnt2[v] != 1) g_cand[v] = 0;
            }
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                    continue;
                if (in->op == IR_CALL && in->call_args) {
                    int is_sp_builtin = (in->call_name && in->call_name[0] == '_'
                                         && in->call_name[1] == '_');
                    for (int k = 0; k < in->call_nargs; k++) {
                        IRValue av = in->call_args[k];
                        if (av < 0 || av >= nv || !g_cand[av]) continue;
                        unsigned char flags = (in->call_arg_on_stack
                                               && in->call_arg_on_stack[k])
                                              ? in->call_arg_on_stack[k] : 0;
                        if (flags || is_sp_builtin) g_cand[av] = 0; /* need home */
                        else g_used[av] = 1;
                    }
                    if (in->call_callee >= 0 && in->call_callee < nv)
                        g_cand[in->call_callee] = 0;
                    continue;
                }
                int a_ok = 0, b_ok = 0;
                if (in->op == IR_LOAD_PTR || in->op == IR_STORE_PTR) {
                    if (in->a >= 0 && in->a < nv && g_local[in->a]) {
                        a_ok = 1;
                        g_used[in->a] = 1;
                    }
                } else if (in->op == IR_ADD && !in->is_float) {
                    int al = (in->a >= 0 && in->a < nv && g_local[in->a]);
                    int bl = (in->b >= 0 && in->b < nv && g_local[in->b]);
                    if (al && !bl) { a_ok = 1; g_used[in->a] = 1; }
                    else if (bl && !al) { b_ok = 1; g_used[in->b] = 1; }
                }
                if (in->a >= 0 && in->a < nv && !a_ok) g_cand[in->a] = 0;
                if (in->op != IR_CBR && in->b >= 0 && in->b < nv && !b_ok)
                    g_cand[in->b] = 0;
                if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2) {
                    if (in->c >= 0 && in->c < nv) g_cand[in->c] = 0;
                    if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
                        g_cand[in->d] = 0;
                }
            }
            for (int v = 0; v < nv; v++) {
                if (g_cand[v] && g_used[v])
                    ra_pinned_alloca_skip[v] = 1;
            }
            free(g_used);
            free(g_local);
            free(def_cnt2);
            free(g_cand);
        }
    }
}

static void ra_clear_pinned_alloca_skip(void) {
    free(ra_pinned_alloca_skip);
    ra_pinned_alloca_skip = NULL;
    ra_pinned_alloca_nv = 0;
}

/* True if SSA value `v` belongs to the register class being allocated in
 * this run: GP (float_class 0) = non-float; SIMD (float_class 1) = float,
 * with width-16 long doubles excluded only when the target keeps them on a
 * special stack path (x86 x87).  Encapsulates the exclusion so a SIMD run
 * leaves such values uncolored (REG_NONE) — their home is a stack slot. */
static int value_in_class(const IRFunction *fn, int v, int float_class,
                          int exclude_16byte_ld) {
    if (ra_pinned_alloca_skip && v >= 0 && v < ra_pinned_alloca_nv
        && ra_pinned_alloca_skip[v])
        return 0;
    if (float_class)
        return value_is_float_class(fn, v)
            && (!exclude_16byte_ld || !value_is_ld(fn, v));
    return !value_is_float_class(fn, v);
}

/* SSA def map: def[v] = instruction index that defines v, or -1. */
static int *ra_build_defs(const IRFunction *fn) {
    int nv = fn->next_value_id;
    int *def = xmalloc((size_t)(nv > 0 ? nv : 1) * sizeof(int));
    for (int i = 0; i < (nv > 0 ? nv : 1); i++) def[i] = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        int d = fn->insts.data[i].dst;
        if (d >= 0 && d < nv) def[d] = (int)i;
    }
    return def;
}

static int def_op_is(const IRFunction *fn, const int *def, IRValue v, IROpcode op) {
    if (v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    return fn->insts.data[def[v]].op == op;
}

/* If v is uniquely-defined ADD(param,imm) (i32 imm), return the PARAM
 * value after COPY peel; else -1.  Used to keep the param live at call
 * sites that rematerialize the ADD into an ABI register. */
static IRValue ra_add_imm_param_base(const IRFunction *fn, const int *def,
                                     const char *unique, IRValue v) {
    if (!fn || !def || !unique || v < 0 || v >= fn->next_value_id)
        return -1;
    if (def[v] < 0 || !unique[v]) return -1;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op != IR_ADD || d->is_float) return -1;
    int64_t imm = 0;
    IRValue base = -1;
    if (d->b >= 0 && def_op_is(fn, def, d->b, IR_CONST)
        && !fn->insts.data[def[d->b]].is_float) {
        imm = fn->insts.data[def[d->b]].imm;
        if (!ra_imm_fits_i32(imm)) return -1;
        base = d->a;
    } else if (d->a >= 0 && def_op_is(fn, def, d->a, IR_CONST)
               && !fn->insts.data[def[d->a]].is_float) {
        imm = fn->insts.data[def[d->a]].imm;
        if (!ra_imm_fits_i32(imm)) return -1;
        base = d->b;
    } else {
        return -1;
    }
    if (base < 0 || base >= fn->next_value_id || def[base] < 0) return -1;
    IRValue bcur = base;
    const IRInst *bd = &fn->insts.data[def[bcur]];
    for (int peel = 0; peel < 4 && bd->op == IR_COPY && bd->a >= 0
         && bd->a < fn->next_value_id && def[bd->a] >= 0 && unique[bd->a];
         peel++) {
        bcur = bd->a;
        bd = &fn->insts.data[def[bcur]];
    }
    if (bd->op != IR_PARAM || bd->force_stack) return -1;
    return bcur;
}


/* Exactly one SSA definition (dst or overflow `c`). */
static char *ra_build_unique_def(const IRFunction *fn) {
    int nv = fn->next_value_id > 0 ? fn->next_value_id : 1;
    unsigned char *cnt = xmalloc((size_t)nv);
    memset(cnt, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && cnt[in->dst] < 2)
            cnt[in->dst]++;
        if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv
            && cnt[in->c] < 2)
            cnt[in->c]++;
    }
    char *unique = xmalloc((size_t)nv);
    for (int i = 0; i < nv; i++)
        unique[i] = (cnt[i] == 1);
    free(cnt);
    return unique;
}

/* Conservative subset of the x86-64 backend's fold_ptr_off /
 * call_integer_sret_folds: unique-def COPY* of &pinned_alloca or
 * (&pinned_alloca)+const, with no runtime realignment (IR_ALLOCA.imm
 * >= 32).  On x86-64 those trees become a static [rbp+off], so
 * INTEGER-register sret stores need no register (or spill) live across
 * the call.  Unpinned or dynamically realigned addresses, every
 * x87_pair dest, and every non-x86-64 backend (which reloads CALL.a
 * through a register after return) still need a post-return pointer. */
static int ra_ptr_folds_pinned_frame(const IRFunction *fn, const int *def,
                                    const char *unique, IRValue v, int depth) {
    if (depth > 8 || !fn || !def || !unique
        || v < 0 || v >= fn->next_value_id || def[v] < 0)
        return 0;
    if (!unique[v]) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op == IR_COPY)
        return ra_ptr_folds_pinned_frame(fn, def, unique, d->a, depth + 1);
    if (d->op == IR_ADDR) {
        IRValue slot = d->a;
        if (slot < 0 || slot >= fn->next_value_id || def[slot] < 0) return 0;
        const IRInst *al = &fn->insts.data[def[slot]];
        if (al->op != IR_ALLOCA || al->alloca_bytes <= 0) return 0;
        if (al->imm >= 32) return 0;
        return 1;
    }
    if (d->op == IR_ADD) {
        if (d->b >= 0 && def_op_is(fn, def, d->b, IR_CONST)
            && !fn->insts.data[def[d->b]].is_float)
            return ra_ptr_folds_pinned_frame(fn, def, unique, d->a, depth + 1);
        if (d->a >= 0 && def_op_is(fn, def, d->a, IR_CONST)
            && !fn->insts.data[def[d->a]].is_float)
            return ra_ptr_folds_pinned_frame(fn, def, unique, d->b, depth + 1);
    }
    return 0;
}

/* When to keep IR_CALL.a in the live set across the call itself.
 * Skipping liveness for a foldable pinned-frame dest is only sound on
 * x86-64, where isel stores RAX/RDX through fold_ptr_off.  The arm64
 * backend reloads the pointer with load_ptrv after the call, so a
 * caller-saved home (or a never-written spill) would be stale. */
static int ra_call_ret_ptr_needs_live_after(const IRFunction *fn, const int *def,
                                           const char *unique, const IRInst *inst) {
    if (!ir_call_ret_ptr_live_after(inst)) return 0;
    if (inst->x87_pair) return 1;
    if (target_current()->arch != TARGET_ARCH_X86_64) return 1;
    return !ra_ptr_folds_pinned_frame(fn, def, unique, inst->a, 0);
}

/* ADDR or (ADDR+const)+… — the bases fold_ptr_off would turn into [rbp+off]. */
static int ra_is_stack_base(const IRFunction *fn, const int *def, IRValue v, int depth) {
    if (depth > 8 || v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op == IR_ADDR) return 1;
    if (d->op != IR_ADD) return 0;
    if (def_op_is(fn, def, d->b, IR_CONST))
        return ra_is_stack_base(fn, def, d->a, depth + 1);
    if (def_op_is(fn, def, d->a, IR_CONST))
        return ra_is_stack_base(fn, def, d->b, depth + 1);
    return 0;
}

static int ra_is_gaddr(const IRFunction *fn, const int *def, IRValue v) {
    return def_op_is(fn, def, v, IR_GADDR) || def_op_is(fn, def, v, IR_GADDR_TLS);
}

static int ra_ok_index(const IRFunction *fn, const int *def, IRValue v) {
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

/* If idx is MUL by 2/4/8 (isel peel_sib_scale), also keep the multiplicand
 * live — emit uses that SSA as the SIB index, not the MUL result. */
static int ra_push_idx(const IRFunction *fn, const int *def, IRValue idx,
                       IRValue *extra, int n, int cap) {
    if (n >= cap || idx < 0) return n;
    extra[n++] = idx;
    if (idx >= fn->next_value_id || def[idx] < 0 || n >= cap) return n;
    const IRInst *md = &fn->insts.data[def[idx]];
    if (md->op == IR_SHL) {
        if (def_op_is(fn, def, md->b, IR_CONST)) {
            int64_t sh = fn->insts.data[def[md->b]].imm;
            if ((sh == 1 || sh == 2 || sh == 3) && md->a >= 0 && n < cap)
                extra[n++] = md->a;
        }
        return n;
    }
    if (md->op != IR_MUL) return n;
    int64_t factor = 0;
    IRValue inner = -1;
    if (def_op_is(fn, def, md->b, IR_CONST)) {
        factor = fn->insts.data[def[md->b]].imm;
        inner = md->a;
    } else if (def_op_is(fn, def, md->a, IR_CONST)) {
        factor = fn->insts.data[def[md->a]].imm;
        inner = md->b;
    } else {
        return n;
    }
    if ((factor == 2 || factor == 4 || factor == 8) && inner >= 0 && n < cap)
        extra[n++] = inner;
    return n;
}

/* Alignment of the alloca behind an ADDR value (peeling ADD+const layers
 * and COPYs).  IR_ALLOCA.imm is set only for alignments >= 16; >= 32 is
 * runtime-realigned into a register at IR_ADDR emission (lea/add/and), so
 * folded [base+disp] accesses re-read that register and the base value
 * must stay live at the access — unlike plain [rbp+off] stack bases. */
static int ra_addr_base_align(const IRFunction *fn, const int *def,
                              IRValue v, int depth) {
    if (depth > 8 || v < 0 || v >= fn->next_value_id || def[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[def[v]];
    if (d->op == IR_COPY)
        return ra_addr_base_align(fn, def, d->a, depth + 1);
    if (d->op == IR_ADDR) {
        if (d->a >= 0 && d->a < fn->next_value_id && def[d->a] >= 0) {
            const IRInst *al = &fn->insts.data[def[d->a]];
            if (al->op == IR_ALLOCA) return (int)al->imm;
        }
        return 0;
    }
    if (d->op == IR_ADD) {
        if (def_op_is(fn, def, d->b, IR_CONST))
            return ra_addr_base_align(fn, def, d->a, depth + 1);
        if (def_op_is(fn, def, d->a, IR_CONST))
            return ra_addr_base_align(fn, def, d->b, depth + 1);
    }
    return 0;
}

/* Extra SSA operands that must stay live at LOAD_PTR/STORE_PTR so isel
   * can emit [base+index] / [rbp+off+index] without the ADD result.  Does
 * not follow COPY (pointer selects are copies of distinct locals).
 * Only GP scalar widths — vector 16-byte loads/stores are not SIB-folded.
 * Only ADDR/GADDR bases with an integer index, matching isel.
 * Peels field-offset ADD(+const) layers so multi-use local-abs folds
 * (bitfield / struct RMW) keep the index live across the load. */
static int ra_same_bb(const IRFunction *fn, int def_idx, int use_idx) {
    if (def_idx < 0 || use_idx < 0 || def_idx >= use_idx) return 0;
    for (int k = def_idx + 1; k < use_idx; k++) {
        IROpcode op = fn->insts.data[k].op;
        if (op == IR_LABEL || op == IR_BR || op == IR_CBR
            || op == IR_BR_TABLE || op == IR_JMP_PTR || op == IR_RETURN)
            return 0;
    }
    return 1;
}

static int addr_fold_extras(const IRFunction *fn, const int *def, IRValue ptr,
                            int width, int mem_idx, IRValue *extra, int cap) {
    int n = 0;
    if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
    if (!def || ptr < 0 || ptr >= fn->next_value_id || def[ptr] < 0) return 0;
    int peeled_const = 0;
    int adj_to_const = 1;
    for (int depth = 0; depth < 8; depth++) {
        if (ptr < 0 || ptr >= fn->next_value_id || def[ptr] < 0) return n;
        int prev_def = def[ptr];
        const IRInst *pd = &fn->insts.data[prev_def];
        if (pd->op == IR_ADD) {
            if (def_op_is(fn, def, pd->b, IR_CONST)
                && !def_op_is(fn, def, pd->a, IR_CONST)) {
                ptr = pd->a;
                peeled_const = 1;
            } else if (def_op_is(fn, def, pd->a, IR_CONST)
                       && !def_op_is(fn, def, pd->b, IR_CONST)) {
                ptr = pd->b;
                peeled_const = 1;
            } else
                break;
        } else if (pd->op == IR_SUB && !pd->is_float
                   && def_op_is(fn, def, pd->b, IR_CONST)
                   && !def_op_is(fn, def, pd->a, IR_CONST)) {
            ptr = pd->a;
            peeled_const = 1;
        } else
            break;
        if (ptr >= 0 && ptr < fn->next_value_id && def[ptr] >= 0
            && def[ptr] + 1 != prev_def) {
            int only_c = 1;
            for (int k = def[ptr] + 1; k < prev_def; k++) {
                if (fn->insts.data[k].op != IR_CONST) { only_c = 0; break; }
            }
            if (!only_c) adj_to_const = 0;
        }
        /* Keep every intermediate peeled base live: fold_gep may stop at any
         * non-adjacent ADD(base, const) layer and emit [base + disp].
         * A plain stack base folds to [rbp+off] and needs no register, but
         * an over-aligned (>= 32) one is runtime-realigned into a register
         * that folded accesses re-read, so it must stay live.  A GADDR base
         * likewise stays live: disp-only folding (af_disp_only_ok) reads
         * gp_home(base)+disp even for non-adjacent accesses instead of the
         * rip-relative absolute form, so the register must not be reused
         * between the GADDR's last IR use and the folded access. */
        if (ptr >= 0 && ptr < fn->next_value_id
            && (!ra_is_stack_base(fn, def, ptr, 0)
                || ra_addr_base_align(fn, def, ptr, 0) >= 32)) {
            if (n < cap) extra[n++] = ptr;
        }
    }
    if (ptr < 0 || ptr >= fn->next_value_id || def[ptr] < 0) return n;
    const IRInst *d = &fn->insts.data[def[ptr]];
    if (d->op != IR_ADD) {
        /* PE ImageBase is above 4GB, so isel cannot use R_X86_64_32S for a
         * local GADDR+const.  It emits [gaddr_reg + disp] instead.  The
         * address has to stay live at that dereference or a later value
         * reuses the register and the load reads the wrong base. */
        if (target_current()->objfmt == TARGET_OBJFMT_PE
            && ra_is_gaddr(fn, def, ptr) && n < cap)
            extra[n++] = ptr;
        return n;
    }
    int a_const = def_op_is(fn, def, d->a, IR_CONST);
    int b_const = def_op_is(fn, def, d->b, IR_CONST);
    int a_stack = ra_is_stack_base(fn, def, d->a, 0);
    int b_stack = ra_is_stack_base(fn, def, d->b, 0);
    /* ADDR+const already folds to [rbp+off]; no extra live regs. */
    if ((a_stack && b_const) || (b_stack && a_const)) return 0;
    if (a_stack && !b_const && ra_ok_index(fn, def, d->b)) {
        if (ra_addr_base_align(fn, def, d->a, 0) >= 32 && n < cap)
            extra[n++] = d->a;
        return ra_push_idx(fn, def, d->b, extra, n, cap);
    }
    if (b_stack && !a_const && ra_ok_index(fn, def, d->a)) {
        if (ra_addr_base_align(fn, def, d->b, 0) >= 32 && n < cap)
            extra[n++] = d->b;
        return ra_push_idx(fn, def, d->a, extra, n, cap);
    }
    if (ra_is_gaddr(fn, def, d->a) && !b_const && ra_ok_index(fn, def, d->b)) {
        if (ra_o1_mode && mem_idx >= 0 && !ra_same_bb(fn, def[ptr], mem_idx))
            return n;
        if (n < cap) extra[n++] = d->a;
        return ra_push_idx(fn, def, d->b, extra, n, cap);
    }
    if (ra_is_gaddr(fn, def, d->b) && !a_const && ra_ok_index(fn, def, d->a)) {
        if (ra_o1_mode && mem_idx >= 0 && !ra_same_bb(fn, def[ptr], mem_idx))
            return n;
        if (n < cap) extra[n++] = d->b;
        return ra_push_idx(fn, def, d->a, extra, n, cap);
    }
    if (ra_o1_mode && !a_const && !b_const) {
        if (def_op_is(fn, def, d->b, IR_MUL) || def_op_is(fn, def, d->b, IR_SHL)) {
            if (d->a >= 0 && n < cap) extra[n++] = d->a;
            return ra_push_idx(fn, def, d->b, extra, n, cap);
        }
        if (def_op_is(fn, def, d->a, IR_MUL) || def_op_is(fn, def, d->a, IR_SHL)) {
            if (d->b >= 0 && n < cap) extra[n++] = d->b;
            return ra_push_idx(fn, def, d->a, extra, n, cap);
        }
        /* Unscaled GEP ADD(base, idx) folded by fold_gep only when adjacent
         * (never across loop-hoisted row pointers). */
        if (!peeled_const || adj_to_const) {
            if (d->a >= 0 && n < cap) extra[n++] = d->a;
            if (d->b >= 0 && n < cap) extra[n++] = d->b;
        }
    }
    return n;
}

/* ================================================================== */
/* Liveness analysis                                                   */
/* ================================================================== */

typedef struct {
    int def_point;         /* instruction index where defined, -1 = never */
    int *use_points;       /* sorted array of use-site instruction indices */
    size_t num_uses;
    size_t cap_uses;
    int live_start;        /* first prog point where value is live */
    int live_end;          /* last prog point where value is live */
    int inline_uses[4];
} LiveInfo;

static void liv_init(LiveInfo *liv, int n) {
    for (int i = 0; i < n; i++) {
        liv[i].def_point = -1;
        liv[i].use_points = liv[i].inline_uses;
        liv[i].num_uses = 0;
        liv[i].cap_uses = 4;
        liv[i].live_start = -1;
        liv[i].live_end = -1;
    }
}

static void liv_free(LiveInfo *liv, int n) {
    for (int i = 0; i < n; i++) {
        if (liv[i].use_points != liv[i].inline_uses)
            free(liv[i].use_points);
    }
    free(liv);
}

static void liv_add_use(LiveInfo *l, int pt) {
    if (l->num_uses >= l->cap_uses) {
        size_t ncap = l->cap_uses * 2;
        if (l->use_points == l->inline_uses) {
            int *p = xmalloc(ncap * sizeof(int));
            memcpy(p, l->inline_uses, l->num_uses * sizeof(int));
            l->use_points = p;
        } else {
            l->use_points = xrealloc(l->use_points, ncap * sizeof(int));
        }
        l->cap_uses = ncap;
    }
    l->use_points[l->num_uses++] = pt;
}

/* Compute liveness for all SSA values in fn.
 * Returns a malloc'd LiveInfo array of length fn->next_value_id. */
/* Vector SIMD ops store through `dst`: it is a pointer USE, not a
 * defined SSA value.  Treating it as a def kills the address early and
 * lets another value reuse its home before the store. */
static int ir_op_vec_store(int op) {
    return op >= IR_VADD && op <= IR_VNARROW;
}

static int add_gep_fold_extras(const IRFunction *fn, const int *def,
                               const IRInst *inst, IRValue *extra, int cap) {
    if (!def || !inst || inst->op != IR_ADD || inst->is_float) return 0;
    int n = 0;
    if (ra_is_gaddr(fn, def, inst->a) && inst->b >= 0)
        return ra_push_idx(fn, def, inst->b, extra, n, cap);
    if (ra_is_gaddr(fn, def, inst->b) && inst->a >= 0)
        return ra_push_idx(fn, def, inst->a, extra, n, cap);
    return 0;
}

static LiveInfo *compute_liveness(const IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0) return NULL;

    LiveInfo *liv = xmalloc(nv * sizeof(LiveInfo));
    liv_init(liv, nv);

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];

        /* LABEL/BR carry no value operands.  CBR's `b` is a label id.
         * DBG_VALUE's operand is an observation, not a use. */
        if (inst->op == IR_LABEL || inst->op == IR_BR ||
            inst->op == IR_DBG_VALUE) continue;

        /* Definition */
        if (inst->dst >= 0 && inst->dst < nv && !ir_op_vec_store(inst->op)) {
            liv[inst->dst].def_point = (int)i;
        }
        if (ir_op_vec_store(inst->op) && inst->dst >= 0 && inst->dst < nv)
            liv_add_use(&liv[inst->dst], (int)i);
        /* IR_CALL.b/c/d are return eightbytes (defs), not uses.  c and d
         * carry the third and fourth eightbyte of a wide HFA result, which
         * AAPCS64 returns in v2/v3; other calls leave them at -1.
         * IR_ADDO/SUBO/MULO define the overflow flag in c. */
        if (inst->op == IR_CALL) {
            if (inst->b >= 0 && inst->b < nv)
                liv[inst->b].def_point = (int)i;
            if (inst->c >= 0 && inst->c < nv)
                liv[inst->c].def_point = (int)i;
            if (inst->d >= 0 && inst->d < nv)
                liv[inst->d].def_point = (int)i;
        } else if (ir_op_with_overflow(inst->op)) {
            if (inst->c >= 0 && inst->c < nv)
                liv[inst->c].def_point = (int)i;
        }

        /* Uses */
        if (inst->a >= 0 && inst->a < nv) liv_add_use(&liv[inst->a], (int)i);
        if (inst->op != IR_CBR && inst->op != IR_CALL &&
            inst->b >= 0 && inst->b < nv) liv_add_use(&liv[inst->b], (int)i);
        if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
            if (inst->c >= 0 && inst->c < nv) liv_add_use(&liv[inst->c], (int)i);
            if (inst->op == IR_RETURN && inst->d >= 0 && inst->d < nv)
                liv_add_use(&liv[inst->d], (int)i);
        }

        /* IR_CALL / IR_ASM: each call_args[k] (and indirect callee) is a use. */
        if (inst->op == IR_CALL || inst->op == IR_ASM) {
            if (inst->op == IR_CALL && inst->call_callee >= 0 && inst->call_callee < nv)
                liv_add_use(&liv[inst->call_callee], (int)i);
            for (int k = 0; k < inst->call_nargs; k++) {
                IRValue av = inst->call_args[k];
                if (av >= 0 && av < nv) liv_add_use(&liv[av], (int)i);
            }
        } else if (inst->op == IR_VNARROW) {
            if (inst->c >= 0 && inst->c < nv) liv_add_use(&liv[inst->c], (int)i);
            if (inst->d >= 0 && inst->d < nv) liv_add_use(&liv[inst->d], (int)i);
            for (int k = 0; k < inst->call_nargs; k++) {
                IRValue av = inst->call_args[k];
                if (av >= 0 && av < nv) liv_add_use(&liv[av], (int)i);
            }
        }
    }

    /* Keep ADD operands live through folded [base+index] loads/stores and
     * match_lea_local_gep ADDs (which peel MUL by 2/4/8 to inner index).
     * Also: call-arg ADD(param,imm) remat keeps the PARAM live at the call. */
    {
        int *def = ra_build_defs(fn);
        char *unique = ra_build_unique_def(fn);
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *inst = &fn->insts.data[i];
            IRValue extra[12];
            int n = 0;
            if (inst->op == IR_LOAD_PTR || inst->op == IR_STORE_PTR)
                n = addr_fold_extras(fn, def, inst->a, inst->width, (int)(inst - fn->insts.data), extra, 12);
            else if (inst->op == IR_ADD)
                n = add_gep_fold_extras(fn, def, inst, extra, 12);
            for (int k = 0; k < n; k++) {
                if (extra[k] >= 0 && extra[k] < nv)
                    liv_add_use(&liv[extra[k]], (int)i);
            }
            if (ra_o1_mode && (inst->op == IR_CALL || inst->op == IR_ASM)
                && inst->call_args) {
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    IRValue pb = ra_add_imm_param_base(fn, def, unique, av);
                    if (pb >= 0 && pb < nv)
                        liv_add_use(&liv[pb], (int)i);
                }
            }
        }
        free(unique);
        free(def);
    }

    /* Compute live_start / live_end for each value. */
    for (int v = 0; v < nv; v++) {
        if (liv[v].num_uses == 0) {
            /* Dead value — live only at its definition point. */
            liv[v].live_start = liv[v].def_point >= 0 ? liv[v].def_point : 0;
            liv[v].live_end   = liv[v].live_start;
        } else {
            liv[v].live_start = liv[v].def_point >= 0 ? liv[v].def_point
                                : liv[v].use_points[0];
            /* Fold extras are appended after the forward scan, so the last
             * slot is not always the latest use. */
            int last_use = liv[v].use_points[0];
            for (size_t u = 1; u < liv[v].num_uses; u++) {
                if (liv[v].use_points[u] > last_use)
                    last_use = liv[v].use_points[u];
            }
            liv[v].live_end = last_use;
        }
    }

    return liv;
}

/* ================================================================== */
/* Interference graph (chordal — SSA guarantees this property)         */
/* ================================================================== */

typedef struct {
    int *neighbors;    /* flattened adjacency for vertex v */
    size_t degree;     /* number of neighbors */
    size_t cap;        /* capacity of neighbors array */
    int inline_nbrs[8];
} IGANode;

typedef struct {
    IGANode *nodes;    /* nodes[v] for v = 0..n-1 */
    int n;
} InterfGraph;

static void ig_init(InterfGraph *g, int n) {
    g->n = n;
    g->nodes = xmalloc(n * sizeof(IGANode));
    for (int i = 0; i < n; i++) {
        g->nodes[i].neighbors = g->nodes[i].inline_nbrs;
        g->nodes[i].degree = 0;
        g->nodes[i].cap = 8;
    }
}

static void ig_free(InterfGraph *g) {
    for (int i = 0; i < g->n; i++) {
        if (g->nodes[i].neighbors != g->nodes[i].inline_nbrs)
            free(g->nodes[i].neighbors);
    }
    free(g->nodes);
    g->nodes = NULL;
    g->n = 0;
}

static void ig_add_edge(InterfGraph *g, int u, int v) {
    if (u == v) return;

    /* Add v to u's adjacency (avoid duplicates). */
    IGANode *un = &g->nodes[u];
    for (size_t i = 0; i < un->degree; i++)
        if (un->neighbors[i] == v) return;
    if (un->degree >= un->cap) {
        size_t ncap = un->cap * 2;
        if (un->neighbors == un->inline_nbrs) {
            int *p = xmalloc(ncap * sizeof(int));
            memcpy(p, un->inline_nbrs, un->degree * sizeof(int));
            un->neighbors = p;
        } else {
            un->neighbors = xrealloc(un->neighbors, ncap * sizeof(int));
        }
        un->cap = ncap;
    }
    un->neighbors[un->degree++] = v;

    /* Add u to v's adjacency. */
    IGANode *vn = &g->nodes[v];
    if (vn->degree >= vn->cap) {
        size_t ncap = vn->cap * 2;
        if (vn->neighbors == vn->inline_nbrs) {
            int *p = xmalloc(ncap * sizeof(int));
            memcpy(p, vn->inline_nbrs, vn->degree * sizeof(int));
            vn->neighbors = p;
        } else {
            vn->neighbors = xrealloc(vn->neighbors, ncap * sizeof(int));
        }
        vn->cap = ncap;
    }
    vn->neighbors[vn->degree++] = u;
}

/* ================================================================== */
/* CFG-aware liveness + interference (correct across loop back edges)  */
/* ================================================================== */

/* Bit-set helpers over an nv-bit vector (packed into 64-bit words). */
typedef struct {
    uint64_t *w;         /* words[num_words] */
    int nv;
    int num_words;
} BitSet;

static uint64_t *g_ra_bs_slab;
static size_t g_ra_bs_slab_cap;
static uint64_t *g_ra_tmp_bs;
static size_t g_ra_tmp_bs_cap;

static void bs_init_buf(BitSet *b, int nv, uint64_t *buf) {
    b->nv = nv;
    b->num_words = (nv + 63) / 64;
    b->w = buf;
    memset(b->w, 0, (size_t)b->num_words * sizeof(uint64_t));
}

static void bs_clear(BitSet *b) {
    memset(b->w, 0, (size_t)b->num_words * sizeof(uint64_t));
}

static int bs_test(const BitSet *b, int v) {
    return (int)((b->w[v >> 6] >> (v & 63)) & 1);
}

static void bs_set(BitSet *b, int v) {
    b->w[v >> 6] |= ((uint64_t)1 << (v & 63));
}

static void bs_clr(BitSet *b, int v) {
    b->w[v >> 6] &= ~((uint64_t)1 << (v & 63));
}

/* dst |= src. Returns 1 if dst changed. */
static int bs_or_changed(BitSet *dst, const BitSet *src) {
    int changed = 0;
    for (int i = 0; i < dst->num_words; i++) {
        uint64_t before = dst->w[i];
        uint64_t after = before | src->w[i];
        if (after != before) changed = 1;
        dst->w[i] = after;
    }
    return changed;
}

/* dst = src. */
static void bs_copy(BitSet *dst, const BitSet *src) {
    memcpy(dst->w, src->w, (size_t)dst->num_words * sizeof(uint64_t));
}

/* Iterate set bits in increasing vertex id, skipping zero 64-bit words
 * without depending on __builtin_ctzll. */
#define BS_FOREACH(bs, v) \
    for (int _wi = 0; _wi < (bs)->num_words; _wi++) \
        if ((bs)->w[_wi] != 0) \
            for (int _bi = 0, _base = _wi << 6; _bi < 64 && _base + _bi < (bs)->nv; _bi++) \
                if (((bs)->w[_wi] >> _bi) & 1ULL) \
                    for (int v = _base + _bi, _once = 1; _once; _once = 0)

/* O1 ifcvt: SELECT of an integer compare also uses the compare operands
 * through the mid arms, so RA must not reuse those homes for arm defs
 * (gcc keeps t live across the true/false leas; we then emit cmp+cmov). */
static int ra_is_int_cmp_op(int op) {
    return op == IR_EQ || op == IR_NE || op == IR_LT
        || op == IR_LE || op == IR_GT || op == IR_GE;
}

/* Compute per-block use[b] and def[b] sets.
 *
 * use[b]  = values read in b before being (re)defined in b
 * def[b]  = values written anywhere in b
 *
 * Note: for a value that is both defined and used in b (e.g., x = x + 1),
 * we treat the use as "before def" iff the read appears strictly before
 * the write in the block's instruction order — the standard dataflow
 * definition of upwards-exposed uses. */
static void compute_use_def(const IRFunction *fn, const CFG *cfg,
                            const int *def, BitSet *use_b, BitSet *def_b) {
    char *unique = ra_o1_mode ? ra_build_unique_def(fn) : NULL;
    for (size_t bi = 0; bi < cfg->num; bi++) {
        bs_clear(&use_b[bi]);
        bs_clear(&def_b[bi]);
        const CFGBlock *blk = &cfg->blocks[bi];
        for (size_t i = blk->start; i < blk->end; i++) {
            const IRInst *inst = &fn->insts.data[i];
            /* LABEL/BR/DBG_VALUE carry no register operands. */
        if (inst->op == IR_LABEL || inst->op == IR_BR ||
            inst->op == IR_DBG_VALUE) continue;

            /* Uses come before def within a single instruction. */
            if (inst->a >= 0 && inst->a < use_b[bi].nv) {
                if (!bs_test(&def_b[bi], inst->a))
                    bs_set(&use_b[bi], inst->a);
            }
            if (inst->op != IR_CBR && inst->op != IR_CALL &&
                inst->b >= 0 && inst->b < use_b[bi].nv) {
                if (!bs_test(&def_b[bi], inst->b))
                    bs_set(&use_b[bi], inst->b);
            }
            if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
                if (inst->c >= 0 && inst->c < use_b[bi].nv &&
                    !bs_test(&def_b[bi], inst->c))
                    bs_set(&use_b[bi], inst->c);
                if (inst->op == IR_RETURN && inst->d >= 0 && inst->d < use_b[bi].nv &&
                    !bs_test(&def_b[bi], inst->d))
                    bs_set(&use_b[bi], inst->d);
                /* Keep cmp operands live to SELECT for O1 ifcvt coloring. */
                if (ra_o1_mode && inst->op == IR_SELECT && !inst->is_float
                    && inst->c >= 0 && inst->c < use_b[bi].nv
                    && def && def[inst->c] >= 0) {
                    const IRInst *cmp = &fn->insts.data[def[inst->c]];
                    if (!cmp->is_float && ra_is_int_cmp_op(cmp->op)) {
                        if (cmp->a >= 0 && cmp->a < use_b[bi].nv
                            && !bs_test(&def_b[bi], cmp->a))
                            bs_set(&use_b[bi], cmp->a);
                        if (cmp->b >= 0 && cmp->b < use_b[bi].nv
                            && !bs_test(&def_b[bi], cmp->b))
                            bs_set(&use_b[bi], cmp->b);
                    }
                }
            }
            if (inst->op == IR_CALL || inst->op == IR_ASM) {
                if (inst->op == IR_CALL && inst->call_callee >= 0
                    && inst->call_callee < use_b[bi].nv
                    && !bs_test(&def_b[bi], inst->call_callee))
                    bs_set(&use_b[bi], inst->call_callee);
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    if (av >= 0 && av < use_b[bi].nv &&
                        !bs_test(&def_b[bi], av))
                        bs_set(&use_b[bi], av);
                    if (unique) {
                        IRValue pb = ra_add_imm_param_base(fn, def, unique, av);
                        if (pb >= 0 && pb < use_b[bi].nv
                            && !bs_test(&def_b[bi], pb))
                            bs_set(&use_b[bi], pb);
                    }
                }
            } else if (inst->op == IR_VNARROW) {
                IRValue extra[2] = { inst->c, inst->d };
                for (int k = 0; k < 2; k++) {
                    IRValue av = extra[k];
                    if (av >= 0 && av < use_b[bi].nv
                        && !bs_test(&def_b[bi], av))
                        bs_set(&use_b[bi], av);
                }
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    if (av >= 0 && av < use_b[bi].nv
                        && !bs_test(&def_b[bi], av))
                        bs_set(&use_b[bi], av);
                }
            }
            if (inst->op == IR_LOAD_PTR || inst->op == IR_STORE_PTR) {
                IRValue extra[12];
                int w = inst->width;
                if (w == 1 || w == 2 || w == 4 || w == 8) {
                    int n = addr_fold_extras(fn, def, inst->a, inst->width, (int)(inst - fn->insts.data), extra, 12);
                    for (int k = 0; k < n; k++) {
                        IRValue v = extra[k];
                        if (v >= 0 && v < use_b[bi].nv && !bs_test(&def_b[bi], v))
                            bs_set(&use_b[bi], v);
                    }
                }
            } else if (inst->op == IR_ADD) {
                IRValue extra[4];
                int n = add_gep_fold_extras(fn, def, inst, extra, 4);
                for (int k = 0; k < n; k++) {
                    IRValue v = extra[k];
                    if (v >= 0 && v < use_b[bi].nv && !bs_test(&def_b[bi], v))
                        bs_set(&use_b[bi], v);
                }
            }
            if (inst->dst >= 0 && inst->dst < def_b[bi].nv) {
                if (ir_op_vec_store(inst->op)) {
                    if (!bs_test(&def_b[bi], inst->dst))
                        bs_set(&use_b[bi], inst->dst);
                } else {
                    bs_set(&def_b[bi], inst->dst);
                }
            }
            /* IR_CALL.b/c/d: second, third and fourth return eightbyte.
             * IR_*O.c: overflow flag. */
            if (inst->op == IR_CALL) {
                if (inst->b >= 0 && inst->b < def_b[bi].nv)
                    bs_set(&def_b[bi], inst->b);
                if (inst->c >= 0 && inst->c < def_b[bi].nv)
                    bs_set(&def_b[bi], inst->c);
                if (inst->d >= 0 && inst->d < def_b[bi].nv)
                    bs_set(&def_b[bi], inst->d);
            } else if (ir_op_with_overflow(inst->op)) {
                if (inst->c >= 0 && inst->c < def_b[bi].nv)
                    bs_set(&def_b[bi], inst->c);
            }
        }
    }
    free(unique);
}

/* Fixed-point compute in[b] / out[b]:
 *   in[b]  = use[b] ∪ (out[b] \ def[b])
 *   out[b] = ⋃_{s ∈ succs(b)} in[s]
 *
 * Iterate blocks in reverse order until nothing changes.  This handles
 * loops naturally: the back edge carries values from body's out to head's in. */
static void compute_live_in_out(const CFG *cfg,
                                const BitSet *use_b, const BitSet *def_b,
                                BitSet *in_b, BitSet *out_b) {
    int changed = 1;
    BitSet tmp;
    size_t tmp_nw = (size_t)((use_b[0].nv + 63) / 64);
    if (tmp_nw > g_ra_tmp_bs_cap) {
        size_t nc = g_ra_tmp_bs_cap ? g_ra_tmp_bs_cap * 2 : 16;
        while (nc < tmp_nw) nc *= 2;
        g_ra_tmp_bs = xrealloc(g_ra_tmp_bs, nc * sizeof(uint64_t));
        g_ra_tmp_bs_cap = nc;
    }
    bs_init_buf(&tmp, use_b[0].nv, g_ra_tmp_bs);

    while (changed) {
        changed = 0;
        /* Process in reverse block order — decent starting heuristic for
         * forward CFGs since terminators come last. */
        for (int bi = (int)cfg->num - 1; bi >= 0; bi--) {
            const CFGBlock *blk = &cfg->blocks[bi];

            /* out[b] = union of in[s] for each succ s */
            bs_clear(&out_b[bi]);
            for (size_t si = 0; si < blk->num_succs; si++) {
                bs_or_changed(&out_b[bi], &in_b[blk->succs[si]]);
            }

            /* in[b] = use[b] ∪ (out[b] \ def[b]) */
            bs_copy(&tmp, &out_b[bi]);
            /* tmp = out \ def */
            for (int wi = 0; wi < tmp.num_words; wi++) {
                tmp.w[wi] &= ~def_b[bi].w[wi];
            }
            /* tmp |= use */
            for (int wi = 0; wi < tmp.num_words; wi++) {
                tmp.w[wi] |= use_b[bi].w[wi];
            }

            /* Did in[bi] change? */
            for (int wi = 0; wi < tmp.num_words; wi++) {
                if (tmp.w[wi] != in_b[bi].w[wi]) {
                    changed = 1;
                    break;
                }
            }
            bs_copy(&in_b[bi], &tmp);
        }
    }
    tmp.w = NULL;
}

/* Build interference graph by walking each block backwards, maintaining
 * the live-set.  At each instruction, dst interferes with every value
 * currently live-out (i.e., in `live` before removing dst).  Then remove
 * dst, add uses.
 *
 * `forbid_mask[v]` (output, k bits wide): OR of color indices this value
 * must NOT be colored to.  Currently set only for values live across an
 * IR_CALL — which cannot occupy a caller-saved register. */
static void build_interf_graph_cfg(const IRFunction *fn, const CFG *cfg,
                                    int nv, InterfGraph *g,
                                    uint32_t *forbid_mask,
                                    int float_class,
                                    const RegClass *cls) {
    ig_init(g, nv);
    for (int v = 0; v < nv; v++) forbid_mask[v] = 0;

    int *ssa_def = ra_build_defs(fn);
    char *unique_def = ra_build_unique_def(fn);
    /* ADDR/ALLOCA never need a callee-saved home. */
    if (!float_class && cls->nregs > 0) {
        uint32_t all = cls->nregs >= 32 ? 0xffffffffu
                                        : (1u << cls->nregs) - 1u;
        uint32_t cs_only = all & ~(uint32_t)cls->caller_saved;
        if (cs_only) {
            for (size_t j = 0; j < fn->insts.len; j++) {
                const IRInst *in = &fn->insts.data[j];
                if ((in->op == IR_ALLOCA || in->op == IR_ADDR)
                    && in->dst >= 0 && in->dst < nv
                    && value_in_class(fn, in->dst, float_class,
                                      cls->exclude_16byte_ld))
                    forbid_mask[in->dst] |= cs_only;
            }
            /* ADD(param, imm) used only as call args: keep out of CS so
             * prologue does not push rbx/r12/… for 9-arg sinks (gcc
             * rematerializes these into ABI temps instead). */
            if (ra_o1_mode) {
                for (size_t j = 0; j < fn->insts.len; j++) {
                    const IRInst *ad = &fn->insts.data[j];
                    if (ad->op != IR_ADD || ad->is_float || ad->dst < 0
                        || ad->dst >= nv)
                        continue;
                    if (!unique_def[ad->dst]) continue;
                    if (!value_in_class(fn, ad->dst, float_class,
                                        cls->exclude_16byte_ld))
                        continue;
                    int has_imm = 0;
                    IRValue base = -1;
                    if (ad->b >= 0 && def_op_is(fn, ssa_def, ad->b, IR_CONST)
                        && !fn->insts.data[ssa_def[ad->b]].is_float) {
                        int64_t imm = fn->insts.data[ssa_def[ad->b]].imm;
                        if (imm >= 0 && imm <= 64) {
                            has_imm = 1; base = ad->a;
                        }
                    } else if (ad->a >= 0
                               && def_op_is(fn, ssa_def, ad->a, IR_CONST)
                               && !fn->insts.data[ssa_def[ad->a]].is_float) {
                        int64_t imm = fn->insts.data[ssa_def[ad->a]].imm;
                        if (imm >= 0 && imm <= 64) {
                            has_imm = 1; base = ad->b;
                        }
                    }
                    if (!has_imm || base < 0 || base >= nv
                        || ssa_def[base] < 0)
                        continue;
                    IRValue bcur = base;
                    const IRInst *bd = &fn->insts.data[ssa_def[bcur]];
                    for (int peel = 0; peel < 4 && bd->op == IR_COPY
                         && bd->a >= 0 && bd->a < nv && ssa_def[bd->a] >= 0
                         && unique_def[bd->a]; peel++) {
                        bcur = bd->a;
                        bd = &fn->insts.data[ssa_def[bcur]];
                    }
                    if (bd->op != IR_PARAM || bd->force_stack) continue;
                    int only_call = 1;
                    int call_sites = 0;
                    for (size_t ui = 0; ui < fn->insts.len && only_call; ui++) {
                        const IRInst *u = &fn->insts.data[ui];
                        if ((u->op == IR_CALL || u->op == IR_ASM)
                            && u->call_args) {
                            int hit = 0;
                            for (int k = 0; k < u->call_nargs; k++)
                                if (u->call_args[k] == ad->dst) {
                                    hit = 1; break;
                                }
                            if (hit) {
                                /* Rematerialized from the param's ABI reg at
                                 * the call: safe only for a single call site.
                                 * Across several calls the param home is
                                 * clobbered by the intervening calls. */
                                if (++call_sites > 1) only_call = 0;
                                continue;
                            }
                        }
                        if (u->op == IR_LABEL || u->op == IR_BR) continue;
                        if (u->op != IR_ADDR && u->a == ad->dst) only_call = 0;
                        else if (u->op != IR_CBR && u->op != IR_CALL
                                 && u->op != IR_ASM && u->b == ad->dst)
                            only_call = 0;
                        else if ((u->op == IR_RETURN || u->op == IR_SELECT || u->op == IR_VDDOT2)
                                 && u->c == ad->dst)
                            only_call = 0;
                    }
                    if (only_call)
                        forbid_mask[ad->dst] |= cs_only;
                }
            }
            /* Stack-incoming scalar PARAMs (7th+ SysV GP / 5th+ Win):
             * forbid callee-saved colors so leaf sinks do not push
             * rbx/r12/…; they rematerialize from the ABI slot instead. */
            if (ra_o1_mode) {
                int gp_i = 0, fp_i = 0;
                int is_win = (target_current()->os == TOS_WINDOWS);
                for (size_t j = 0; j < fn->insts.len; j++) {
                    const IRInst *in = &fn->insts.data[j];
                    if (in->op != IR_PARAM) break;
                    if (in->dst < 0 || in->dst >= nv) continue;
                    if (!value_in_class(fn, in->dst, float_class,
                                        cls->exclude_16byte_ld))
                        continue;
                    int is_f = value_is_float_class(fn, in->dst);
                    int is_ld = value_is_ld(fn, in->dst);
                    int on_stack = 0;
                    if (in->force_stack || is_ld)
                        on_stack = 1;
                    else if (is_f) {
                        int lim = is_win ? 4 : 8;
                        int slot = is_win ? (gp_i + fp_i) : fp_i;
                        if (slot >= lim) on_stack = 1;
                        fp_i++;
                        if (is_win) gp_i++; /* Win shares slots */
                    } else {
                        int lim = is_win ? 4 : 6;
                        int slot = is_win ? (gp_i + fp_i) : gp_i;
                        if (slot >= lim) on_stack = 1;
                        gp_i++;
                    }
                    if (on_stack && !is_f)
                        forbid_mask[in->dst] |= cs_only;
                }
            }
        }
    }

    BitSet *use_b = xmalloc(cfg->num * sizeof(BitSet));
    BitSet *def_b = xmalloc(cfg->num * sizeof(BitSet));
    BitSet *in_b  = xmalloc(cfg->num * sizeof(BitSet));
    BitSet *out_b = xmalloc(cfg->num * sizeof(BitSet));
    size_t nw = (size_t)((nv + 63) / 64);
    size_t slab_need = (4 * cfg->num + 1) * (nw ? nw : 1);
    if (slab_need > g_ra_bs_slab_cap) {
        size_t nc = g_ra_bs_slab_cap ? g_ra_bs_slab_cap * 2 : 1024;
        while (nc < slab_need) nc *= 2;
        g_ra_bs_slab = xrealloc(g_ra_bs_slab, nc * sizeof(uint64_t));
        g_ra_bs_slab_cap = nc;
    }
    memset(g_ra_bs_slab, 0, slab_need * sizeof(uint64_t));
    size_t stride = nw ? nw : 1;
    for (size_t bi = 0; bi < cfg->num; bi++) {
        use_b[bi].nv = nv; use_b[bi].num_words = (int)nw; use_b[bi].w = g_ra_bs_slab + (4 * bi + 0) * stride;
        def_b[bi].nv = nv; def_b[bi].num_words = (int)nw; def_b[bi].w = g_ra_bs_slab + (4 * bi + 1) * stride;
        in_b[bi].nv  = nv; in_b[bi].num_words  = (int)nw; in_b[bi].w  = g_ra_bs_slab + (4 * bi + 2) * stride;
        out_b[bi].nv = nv; out_b[bi].num_words = (int)nw; out_b[bi].w = g_ra_bs_slab + (4 * bi + 3) * stride;
    }

    compute_use_def(fn, cfg, ssa_def, use_b, def_b);
    compute_live_in_out(cfg, use_b, def_b, in_b, out_b);

    BitSet live;
    live.nv = nv; live.num_words = (int)nw; live.w = g_ra_bs_slab + (4 * cfg->num) * stride;

    /* Pass 1: Walk instructions backwards in each block to collect initial
     * IR_CALL forbid_mask constraints for values live across calls. */
    for (size_t bi = 0; bi < cfg->num; bi++) {
        const CFGBlock *blk = &cfg->blocks[bi];
        bs_copy(&live, &out_b[bi]);

        for (size_t i = blk->end; i > blk->start; i--) {
            const IRInst *inst = &fn->insts.data[i - 1];
            /* LABEL/BR/DBG_VALUE carry no register operands. */
        if (inst->op == IR_LABEL || inst->op == IR_BR ||
            inst->op == IR_DBG_VALUE) continue;

            /* Result-slot pointer is used after return (RAX/RDX or fstpt)
             * unless INTEGER sret already folds to a static [rbp+off]. */
            if (inst->op == IR_CALL
                && ra_call_ret_ptr_needs_live_after(fn, ssa_def, unique_def, inst)
                && inst->a < nv
                && value_in_class(fn, inst->a, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->a);

            if (inst->op == IR_CALL || inst->op == IR_ASM
                || (inst->op == IR_GADDR_TLS
                    && target_current()->arch == TARGET_ARCH_ARM64)) {
                BS_FOREACH(&live, over) {
                    unsigned call_clobbers = (inst->op == IR_CALL)
                        ? ra_call_clobbers(fn, inst, cls, float_class, (int)over)
                        : cls->caller_saved;
                    if ((int)over != inst->dst && (int)over != inst->b &&
                        (int)over != inst->c && (int)over != inst->d &&
                        value_in_class(fn, (int)over, float_class, cls->exclude_16byte_ld))
                        forbid_mask[over] |= call_clobbers;
                }
            }

            if (inst->dst >= 0 && inst->dst < nv &&
                value_in_class(fn, inst->dst, float_class, cls->exclude_16byte_ld)
                && !ir_op_vec_store(inst->op)) {
                if (ra_o1_mode || inst->op != IR_COPY)
                    bs_clr(&live, inst->dst);
            }
            /* An IR_CALL's b/c/d are return eightbytes -- all defined here,
             * all live on to the matching IR_RETURN.  Clear them as defs. */
            if (inst->op == IR_CALL) {
                IRValue dv[3] = { inst->b, inst->c, inst->d };
                for (int q = 0; q < 3; q++) {
                    if (dv[q] >= 0 && dv[q] < nv &&
                        value_in_class(fn, dv[q], float_class, cls->exclude_16byte_ld))
                        bs_clr(&live, dv[q]);
                }
            } else if (ir_op_with_overflow(inst->op) && inst->c >= 0 && inst->c < nv
                       && value_in_class(fn, inst->c, float_class, cls->exclude_16byte_ld)) {
                bs_clr(&live, inst->c);
            }

            if (inst->a >= 0 && inst->a < nv &&
                value_in_class(fn, inst->a, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->a);
            if (inst->op != IR_CBR && inst->op != IR_CALL &&
                inst->b >= 0 && inst->b < nv &&
                value_in_class(fn, inst->b, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->b);
            if (ir_op_vec_store(inst->op) && inst->dst >= 0 && inst->dst < nv
                && value_in_class(fn, inst->dst, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->dst);
            if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
                if (inst->c >= 0 && inst->c < nv &&
                    value_in_class(fn, inst->c, float_class, cls->exclude_16byte_ld))
                    bs_set(&live, inst->c);
                if (inst->op == IR_RETURN && inst->d >= 0 && inst->d < nv &&
                    value_in_class(fn, inst->d, float_class, cls->exclude_16byte_ld))
                    bs_set(&live, inst->d);
                if (ra_o1_mode && !float_class && inst->op == IR_SELECT
                    && !inst->is_float && inst->c >= 0 && inst->c < nv
                    && ssa_def[inst->c] >= 0) {
                    const IRInst *cmp = &fn->insts.data[ssa_def[inst->c]];
                    if (!cmp->is_float && ra_is_int_cmp_op(cmp->op)) {
                        if (cmp->a >= 0 && cmp->a < nv
                            && value_in_class(fn, cmp->a, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, cmp->a);
                        if (cmp->b >= 0 && cmp->b < nv
                            && value_in_class(fn, cmp->b, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, cmp->b);
                    }
                }
            }
            if (inst->op == IR_CALL || inst->op == IR_ASM) {
                if (inst->op == IR_CALL && inst->call_callee >= 0
                    && inst->call_callee < nv
                    && value_in_class(fn, inst->call_callee, float_class,
                                      cls->exclude_16byte_ld))
                    bs_set(&live, inst->call_callee);
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    if (av >= 0 && av < nv &&
                        value_in_class(fn, av, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, av);
                    if (ra_o1_mode && unique_def) {
                        IRValue pb = ra_add_imm_param_base(fn, ssa_def, unique_def, av);
                        if (pb >= 0 && pb < nv
                            && value_in_class(fn, pb, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, pb);
                    }
                }
            } else if (inst->op == IR_VNARROW) {
                IRValue extra[2] = { inst->c, inst->d };
                for (int k = 0; k < 2; k++) {
                    IRValue av = extra[k];
                    if (av >= 0 && av < nv
                        && value_in_class(fn, av, float_class,
                                          cls->exclude_16byte_ld))
                        bs_set(&live, av);
                }
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    if (av >= 0 && av < nv
                        && value_in_class(fn, av, float_class,
                                          cls->exclude_16byte_ld))
                        bs_set(&live, av);
                }
            }
            if (inst->op == IR_LOAD_PTR || inst->op == IR_STORE_PTR) {
                IRValue extra[12];
                int n = addr_fold_extras(fn, ssa_def, inst->a, inst->width, (int)(inst - fn->insts.data), extra, 12);
                for (int k = 0; k < n; k++) {
                    IRValue v = extra[k];
                    if (v >= 0 && v < nv && value_in_class(fn, v, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, v);
                }
            } else if (inst->op == IR_ADD) {
                IRValue extra[4];
                int n = add_gep_fold_extras(fn, ssa_def, inst, extra, 4);
                for (int k = 0; k < n; k++) {
                    IRValue v = extra[k];
                    if (v >= 0 && v < nv && value_in_class(fn, v, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, v);
                }
            }
        }
    }

    /* Pass 1b (legacy non-O1 va_scratch mode only): at -O1, precise COPY
     * liveness + biased coloring keeps call-survival exact without over-
     * forbidding short-lived temps derived from call-surviving values. */
    if (ra_reserve_va_scratch && !ra_o1_mode) {
        int changed = 1;
        while (changed) {
            changed = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *inst = &fn->insts.data[i];
                int d = inst->dst, a = inst->a;
                if (d < 0 || d >= nv || a < 0 || a >= nv) continue;
                if (!value_in_class(fn, d, float_class, cls->exclude_16byte_ld))
                    continue;
                if (!value_in_class(fn, a, float_class, cls->exclude_16byte_ld))
                    continue;
                if (inst->op == IR_COPY) {
                    uint32_t m = forbid_mask[d] | forbid_mask[a];
                    if (forbid_mask[d] != m) { forbid_mask[d] = m; changed = 1; }
                    if (forbid_mask[a] != m) { forbid_mask[a] = m; changed = 1; }
                } else if (inst->op == IR_ADD || inst->op == IR_SUB) {
                    uint32_t m = forbid_mask[d] | forbid_mask[a];
                    if (forbid_mask[d] != m) { forbid_mask[d] = m; changed = 1; }
                }
            }
        }
    }

    /* Pass 2: Build interference graph by walking instructions backwards. */
    for (size_t bi = 0; bi < cfg->num; bi++) {
        const CFGBlock *blk = &cfg->blocks[bi];
        bs_copy(&live, &out_b[bi]);

        for (size_t i = blk->end; i > blk->start; i--) {
            const IRInst *inst = &fn->insts.data[i - 1];
            /* LABEL/BR/DBG_VALUE carry no register operands. */
        if (inst->op == IR_LABEL || inst->op == IR_BR ||
            inst->op == IR_DBG_VALUE) continue;

            /* Keep the post-return dest pointer in the live set so it
             * interferes across the call, except INTEGER sret dests that
             * fold to [rbp+off] and never need a register after return. */
            if (inst->op == IR_CALL
                && ra_call_ret_ptr_needs_live_after(fn, ssa_def, unique_def, inst)
                && inst->a < nv
                && value_in_class(fn, inst->a, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->a);

            if (inst->dst >= 0 && inst->dst < nv &&
                value_in_class(fn, inst->dst, float_class, cls->exclude_16byte_ld)
                && !ir_op_vec_store(inst->op)) {
                BS_FOREACH(&live, other) {
                    if (!value_in_class(fn, (int)other, float_class, cls->exclude_16byte_ld))
                        continue;
                    if ((int)other != inst->dst) {
                        /* A copy's source holds the same value as the dest
                         * afterwards, so they may share a register.  Real
                         * conflicts are recorded at other definitions. */
                        if (inst->op == IR_COPY && (int)other == inst->a)
                            continue;
                        ig_add_edge(g, inst->dst, (int)other);
                    }
                }
                if (ra_o1_mode || inst->op != IR_COPY)
                    bs_clr(&live, inst->dst);
            }
            /* An IR_CALL's b/c/d are return eightbytes -- all defined here,
             * all live on to the matching IR_RETURN.  c and d carry the
             * third and fourth eightbyte of a wide HFA result.
             *
             * They must also interfere with *each other*: the edges to the
             * live set only reach what was already live, and none of them is
             * live yet at its own definition point.  Without the pairwise
             * edges two of the four came back sharing a register, so the
             * third and fourth elements both held the second's bits. */
            if (inst->op == IR_CALL) {
                IRValue rv[4] = { inst->dst, inst->b, inst->c, inst->d };
                for (int r = 1; r < 4; r++) {
                    if (rv[r] < 0 || rv[r] >= nv) continue;
                    if (!value_in_class(fn, rv[r], float_class,
                                        cls->exclude_16byte_ld))
                        continue;
                    BS_FOREACH(&live, other) {
                        if (!value_in_class(fn, (int)other, float_class,
                                            cls->exclude_16byte_ld))
                            continue;
                        if ((int)other != rv[r])
                            ig_add_edge(g, rv[r], (int)other);
                    }
                }
                for (int r = 0; r < 4; r++)
                    for (int q = r + 1; q < 4; q++) {
                        if (rv[r] < 0 || rv[r] >= nv ||
                            rv[q] < 0 || rv[q] >= nv) continue;
                        if (!value_in_class(fn, rv[r], float_class,
                                            cls->exclude_16byte_ld)
                            || !value_in_class(fn, rv[q], float_class,
                                               cls->exclude_16byte_ld))
                            continue;
                        ig_add_edge(g, rv[r], rv[q]);
                    }
                for (int r = 1; r < 4; r++) {
                    if (rv[r] >= 0 && rv[r] < nv &&
                        value_in_class(fn, rv[r], float_class,
                                       cls->exclude_16byte_ld))
                        bs_clr(&live, rv[r]);
                }
            } else if (ir_op_with_overflow(inst->op) && inst->c >= 0 && inst->c < nv
                       && value_in_class(fn, inst->c, float_class,
                                         cls->exclude_16byte_ld)) {
                /* Overflow flag is a second def of ADDO/SUBO/MULO. */
                BS_FOREACH(&live, other) {
                    if (!value_in_class(fn, (int)other, float_class,
                                        cls->exclude_16byte_ld))
                        continue;
                    if ((int)other != inst->c)
                        ig_add_edge(g, inst->c, (int)other);
                }
                if (inst->dst >= 0 && inst->dst < nv)
                    ig_add_edge(g, inst->c, inst->dst);
                bs_clr(&live, inst->c);
            }
            if (inst->op == IR_VNARROW) {
                IRValue vv[7] = { inst->a, inst->b, inst->c, inst->d,
                                  inst->call_nargs > 0 ? inst->call_args[0] : -1,
                                  inst->call_nargs > 1 ? inst->call_args[1] : -1,
                                  inst->call_nargs > 2 ? inst->call_args[2] : -1 };
                for (int q = 0; q < 7; q++) {
                    if (vv[q] < 0 || vv[q] >= nv
                        || !value_in_class(fn, vv[q], float_class,
                                           cls->exclude_16byte_ld))
                        continue;
                    for (int r = q + 1; r < 7; r++) {
                        if (vv[r] >= 0 && vv[r] < nv
                            && value_in_class(fn, vv[r], float_class,
                                              cls->exclude_16byte_ld))
                            ig_add_edge(g, vv[q], vv[r]);
                    }
                }
            }

            if (inst->a >= 0 && inst->a < nv &&
                value_in_class(fn, inst->a, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->a);
            if (inst->op != IR_CBR && inst->op != IR_CALL &&
                inst->b >= 0 && inst->b < nv &&
                value_in_class(fn, inst->b, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->b);
            if (ir_op_vec_store(inst->op) && inst->dst >= 0 && inst->dst < nv
                && value_in_class(fn, inst->dst, float_class, cls->exclude_16byte_ld))
                bs_set(&live, inst->dst);
            if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
                if (inst->c >= 0 && inst->c < nv &&
                    value_in_class(fn, inst->c, float_class, cls->exclude_16byte_ld))
                    bs_set(&live, inst->c);
                if (inst->op == IR_RETURN && inst->d >= 0 && inst->d < nv &&
                    value_in_class(fn, inst->d, float_class, cls->exclude_16byte_ld))
                    bs_set(&live, inst->d);
                if (ra_o1_mode && !float_class && inst->op == IR_SELECT
                    && !inst->is_float && inst->c >= 0 && inst->c < nv
                    && ssa_def[inst->c] >= 0) {
                    const IRInst *cmp = &fn->insts.data[ssa_def[inst->c]];
                    if (!cmp->is_float && ra_is_int_cmp_op(cmp->op)) {
                        if (cmp->a >= 0 && cmp->a < nv
                            && value_in_class(fn, cmp->a, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, cmp->a);
                        if (cmp->b >= 0 && cmp->b < nv
                            && value_in_class(fn, cmp->b, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, cmp->b);
                    }
                }
            }
            if (inst->op == IR_CALL || inst->op == IR_ASM) {
                if (inst->op == IR_CALL && inst->call_callee >= 0
                    && inst->call_callee < nv
                    && value_in_class(fn, inst->call_callee, float_class,
                                      cls->exclude_16byte_ld))
                    bs_set(&live, inst->call_callee);
                for (int k = 0; k < inst->call_nargs; k++) {
                    IRValue av = inst->call_args[k];
                    if (av >= 0 && av < nv &&
                        value_in_class(fn, av, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, av);
                    if (ra_o1_mode && unique_def) {
                        IRValue pb = ra_add_imm_param_base(fn, ssa_def, unique_def, av);
                        if (pb >= 0 && pb < nv
                            && value_in_class(fn, pb, float_class,
                                              cls->exclude_16byte_ld))
                            bs_set(&live, pb);
                    }
                }
            }
            if (inst->op == IR_LOAD_PTR || inst->op == IR_STORE_PTR) {
                IRValue extra[12];
                int n = addr_fold_extras(fn, ssa_def, inst->a, inst->width, (int)(inst - fn->insts.data), extra, 12);
                for (int k = 0; k < n; k++) {
                    IRValue v = extra[k];
                    if (v >= 0 && v < nv && value_in_class(fn, v, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, v);
                }
            } else if (inst->op == IR_ADD) {
                IRValue extra[4];
                int n = add_gep_fold_extras(fn, ssa_def, inst, extra, 4);
                for (int k = 0; k < n; k++) {
                    IRValue v = extra[k];
                    if (v >= 0 && v < nv && value_in_class(fn, v, float_class, cls->exclude_16byte_ld))
                        bs_set(&live, v);
                }
            }
        }
    }

    /* Pass 2b (arm64 GP only): all integer arguments arrive simultaneously in
     * x0..x7 and the prologue routes each incoming register to its home.  The
     * normal backward walk only connects a parameter's SSA value to what it
     * meets inside the body, so two parameters whose short live ranges never
     * overlap there could be given the SAME home (e.g. an arg resident in x2
     * and another routed x1->x2); the prologue then overwrites the resident
     * value before the body reads it.  Register-passed parameters therefore
     * pairwise interfere: their homes must be distinct so the entry shuffle is
     * an injective permutation it can realise.  Stack parameters are not in a
     * register and are left out. */
    if (!float_class && target_current()->arch == TARGET_ARCH_ARM64) {
        int gp[8], ngp = 0;
        for (size_t i = 0; i < (size_t)nv && i < fn->insts.len && ngp < 8
                       && fn->insts.data[i].op == IR_PARAM; i++) {
            IRValue pv = fn->insts.data[i].dst;
            if (!fn->insts.data[i].force_stack && pv >= 0 && pv < nv &&
                value_in_class(fn, pv, 0, cls->exclude_16byte_ld))
                gp[ngp++] = pv;
        }
        for (int a = 0; a < ngp; a++)
            for (int b = a + 1; b < ngp; b++)
                ig_add_edge(g, gp[a], gp[b]);
    } else if (ra_o1_mode && target_current()->arch == TARGET_ARCH_X86_64) {
        int max_reg_params = (target_current()->os == TOS_WINDOWS) ? 4 : (float_class ? 8 : 6);
        int ps[8], np = 0;
        for (size_t i = 0; i < fn->insts.len && np < max_reg_params
                       && fn->insts.data[i].op == IR_PARAM; i++) {
            IRValue pv = fn->insts.data[i].dst;
            if (!fn->insts.data[i].force_stack && pv >= 0 && pv < nv &&
                value_in_class(fn, pv, float_class, cls->exclude_16byte_ld))
                ps[np++] = pv;
        }
        for (int a = 0; a < np; a++)
            for (int b = a + 1; b < np; b++)
                ig_add_edge(g, ps[a], ps[b]);
    }

    free(use_b); free(def_b); free(in_b); free(out_b);
    free(ssa_def);
    free(unique_def);
}


/* ================================================================== */
/* MCS — Maximum Cardinality Search                                    */
/*                                                                      */
/* For chordal graphs, the REVERSE of the MCS order is a Perfect        */
/* Elimination Ordering.  We return the order in which vertices should  */
/* be COLORED (i.e., reverse MCS = PEO).                                */
/* ================================================================== */

static int *compute_mcs_order(const InterfGraph *g) {
    int n = g->n;
    int *order = xmalloc(n * sizeof(int));
    int *weight = xmalloc(n * sizeof(int));
    int *picked = xmalloc(n * sizeof(int));

    memset(weight, 0, n * sizeof(int));
    memset(picked, 0, n * sizeof(int));

    /* Bucket queue: weights are in [0, n), so we keep an array of buckets
     * indexed by weight.  Each bucket is a linked list of vertices that
     * have EVER had that weight.  A vertex may appear in multiple buckets
     * (stale entries) when its weight increases; we skip those at pick
     * time by checking weight[v] == current_bucket.  This makes "pick max
     * weight" O(1) amortized — overall O(n + m) instead of O(n²), which
     * matters for large functions (e.g. 20151204.c's 32KB array init has
     * ~143K virtual registers, where O(n²) would be ~2×10^10 ops). */
    int *head = xmalloc((n + 1) * sizeof(int));  /* head[w] = first vertex, -1 if empty */
    int *lnk  = xmalloc(n * sizeof(int));          /* lnk[v] = next vertex in bucket */
    int *in_bucket = xmalloc(n * sizeof(int));     /* in_bucket[v] = weight bucket v is linked from */
    for (int w = 0; w <= n; w++) head[w] = -1;
    for (int v = 0; v < n; v++) { lnk[v] = -1; in_bucket[v] = -1; }
    /* Initially all vertices have weight 0 → put them in bucket 0. */
    for (int v = 0; v < n; v++) {
        lnk[v] = head[0];
        head[0] = v;
        in_bucket[v] = 0;
    }
    int max_w = 0;  /* current highest non-empty bucket */

    /* Build order from last-coloring to first-coloring.
     * pos goes n-1 → 0, storing vertices to be colored last → first. */
    for (int pos = n - 1; pos >= 0; pos--) {
        /* Find the highest bucket with a valid (unpicked, current-weight) vertex. */
        int best;
        for (;;) {
            while (max_w > 0 && head[max_w] < 0) max_w--;
            if (head[max_w] < 0) {
                /* Should not happen, but fall back to linear scan. */
                best = -1;
                for (int v = 0; v < n; v++) {
                    if (!picked[v]) { best = v; break; }
                }
                break;
            }
            best = head[max_w];
            head[max_w] = lnk[best];  /* remove from front of bucket */
            /* Valid if unpicked AND still in this bucket (weight matches). */
            if (!picked[best] && in_bucket[best] == max_w) {
                break;
            }
            /* Otherwise stale — continue scanning. */
        }

        picked[best] = 1;
        /* "best" was the highest-weight vertex → it goes late in coloring order.
         * We place it at position pos, which goes from n-1 down to 0.
         * So order[0] = first to color (last MCS pick), order[n-1] = last to color. */
        order[pos] = best;

        /* Increment weights of unpicked neighbors. */
        for (size_t j = 0; j < g->nodes[best].degree; j++) {
            int w = g->nodes[best].neighbors[j];
            if (!picked[w]) {
                int nw = ++weight[w];
                /* Add w to front of bucket[nw].  We do NOT remove it from
                 * its old bucket — that entry becomes stale and is skipped
                 * at pick time via the in_bucket check. */
                lnk[w] = head[nw];
                head[nw] = w;
                in_bucket[w] = nw;
                if (nw > max_w) max_w = nw;
            }
        }
    }

    free(head);
    free(lnk);
    free(in_bucket);
    free(weight);
    free(picked);
    return order;
}

/* Natural-loop depth helper kept for the non-O1 spill fallback below;
 * -O1 spill costs use BranchProfile frequencies instead. */

static int estimate_loop_depth(int block_id, const CFG *cfg) {
    int depth = 0;
    const CFGBlock *b = &cfg->blocks[block_id];
    for (size_t s = 0; s < b->num_succs; s++) {
        int succ = b->succs[s];
        for (size_t p = 0; p < cfg->blocks[succ].num_preds; p++) {
            if (succ <= block_id) { depth++; break; }
        }
    }
    return depth > 0 ? 1 : 0;
}

/* Find the CFG block containing instruction at index inst_idx. */
static int find_block_for_inst(const CFG *cfg, int inst_idx) {
    for (size_t bi = 0; bi < cfg->num; bi++) {
        if ((size_t)inst_idx >= cfg->blocks[bi].start &&
            (size_t)inst_idx < cfg->blocks[bi].end)
            return (int)bi;
    }
    return 0;
}

/* ================================================================== */
/* Spill-cost estimation                                               */
/* ================================================================== */

static int *build_def_index(const IRFunction *fn) {
    int n = fn ? fn->next_value_id : 0;
    int *idx;
    size_t i;
    if (n < 0) n = 0;
    idx = xmalloc((size_t)n * sizeof(int));
    for (i = 0; i < (size_t)n; i++) idx[i] = -1;
    if (!fn) return idx;
    for (i = 0; i < fn->insts.len; i++) {
        int d = fn->insts.data[i].dst;
        if (d >= 0 && d < n) idx[d] = (int)i;
    }
    return idx;
}

static int ssa_is_frame_ext(const IRFunction *fn, int v, const int *def_at) {
    int depth;
    if (!fn || !def_at || v < 0 || v >= fn->next_value_id) return 0;
    for (depth = 0; depth < 6; depth++) {
        int at = def_at[v];
        const IRInst *d;
        if (at < 0 || (size_t)at >= fn->insts.len) return 0;
        d = &fn->insts.data[at];
        if (d->op == IR_LOAD || d->op == IR_LOAD_PTR)
            return 1;
        if (d->op == IR_COPY || d->op == IR_SEXT || d->op == IR_ZEXT
            || d->op == IR_TRUNC) {
            v = d->a;
            if (v < 0 || v >= fn->next_value_id) return 0;
            continue;
        }
        return 0;
    }
    return 0;
}

static int freq_weight(int freq) {
    /* Quantize static frequency onto the same 8^k ladder the previous
     * natural-loop-depth heuristic used (1,8,64,...,32768).  Branch
     * probability still decides the weight — a cold block inside a
     * syntactic loop stays cheap to spill — without changing the
     * magnitude classes RA's eviction thresholds expect. */
    if (freq <= 0) return 1;
    if (freq <= BR_PROB_BASE) return 1;
    if (freq <= BR_PROB_BASE * 20) return 8;
    if ((int64_t)freq <= (int64_t)BR_PROB_BASE * 200) return 64;
    if ((int64_t)freq <= (int64_t)BR_PROB_BASE * 2000) return 512;
    if ((int64_t)freq <= (int64_t)BR_PROB_BASE * 20000) return 4096;
    return 32768;
}

static int compute_spill_cost(int v, const LiveInfo *liv, const CFG *cfg,
                              const IRFunction *fn, const int *def_at,
                              const int *inst_blk, const int *block_freq) {
    const LiveInfo *l = &liv[v];
    int64_t cost = 0;
    if (ra_o1_mode && inst_blk && block_freq) {
        for (size_t i = 0; i < l->num_uses; i++) {
            int pt = l->use_points[i];
            int blk = (pt >= 0 && (size_t)pt < fn->insts.len) ? inst_blk[pt] : 0;
            cost += freq_weight(block_freq[blk]);
        }
        if (l->def_point >= 0 && (size_t)l->def_point < fn->insts.len) {
            int blk = inst_blk[l->def_point];
            cost += freq_weight(block_freq[blk]);
            if (block_freq[blk] > BR_PROB_BASE) {
                for (size_t i = 0; i < l->num_uses; i++) {
                    int pt = l->use_points[i];
                    int ub = (pt >= 0 && (size_t)pt < fn->insts.len) ? inst_blk[pt] : blk;
                    if (ub != blk && block_freq[ub] > BR_PROB_BASE) {
                        cost *= 2;
                        break;
                    }
                }
            }
        }
        /* Constants and local/frame addresses are cheap or folded directly
         * into instructions/addressing modes; prefer keeping computed and
         * loop-carried values in registers over them. */
        if (def_at && v >= 0 && v < fn->next_value_id && def_at[v] >= 0) {
            int dop = fn->insts.data[def_at[v]].op;
            if (dop == IR_CONST && !fn->insts.data[def_at[v]].is_float
                && l->def_point == def_at[v])
                cost = 1;
            else if (dop == IR_GADDR || dop == IR_GADDR_TLS || dop == IR_ADDR) {
                /* Sole in-block lea is cheap to remat.  A GADDR reused by a
                 * later loop (gcc ivsr &buf) must stay colored — keep the
                 * cross-loop cost computed above. */
                int cross = 0;
                if (l->def_point >= 0 && (size_t)l->def_point < fn->insts.len) {
                    int db = inst_blk[l->def_point];
                    for (size_t ui = 0; ui < l->num_uses; ui++) {
                        int pt = l->use_points[ui];
                        int ub = (pt >= 0 && (size_t)pt < fn->insts.len)
                                 ? inst_blk[pt] : db;
                        if (ub != db) { cross = 1; break; }
                    }
                }
                if (!cross) cost = 1;
            }
        }
        if (cost <= 0) cost = 1;
        if (cost > 0x3fffffff) cost = 0x3fffffff;
        return (int)cost;
    }
    for (size_t i = 0; i < l->num_uses; i++) {
        int blk = find_block_for_inst(cfg, l->use_points[i]);
        cost += 1 + estimate_loop_depth(blk, cfg) * 10;
    }
    if (l->def_point >= 0) {
        int blk = find_block_for_inst(cfg, l->def_point);
        cost += 1 + estimate_loop_depth(blk, cfg) * 10;
    }
    if (cost <= 0) cost = 1;
    if (ssa_is_frame_ext(fn, v, def_at))
        cost *= 64;
    if (cost > 0x3fffffff) cost = 0x3fffffff;
    return (int)cost;
}

/* ================================================================== */
/* Greedy coloring with spill heuristic + O1 copy/param bias          */
/* ================================================================== */

static int find_color_for_reg(const RegClass *cls, int reg_code) {
    for (int c = 0; c < cls->nregs; c++)
        if (cls->regs[c] == reg_code) return c;
    return -1;
}

static void greedy_color(const InterfGraph *g, const int *order,
                         const LiveInfo *liv, const CFG *cfg,
                         const uint32_t *forbid_mask,
                         int *colors, int *spill_slots, int *num_spills,
                         const RegClass *cls, const IRFunction *fn,
                         int float_class) {
    int n = g->n;
    int k = cls->nregs;
    if (k > 32) {
        fprintf(stderr, "fakecc: register class has %d regs (max 32)\n", k);
        exit(1);
    }

    int *inst_blk = NULL;
    int *block_freq = NULL;
    BranchProfile bp;
    memset(&bp, 0, sizeof(bp));
    if (ra_o1_mode && fn) {
        branch_profile_compute(&bp, cfg, fn);
        block_freq = bp.block_freq;
        inst_blk = xmalloc((fn->insts.len ? fn->insts.len : 1) * sizeof(int));
        memset(inst_blk, 0, (fn->insts.len ? fn->insts.len : 1) * sizeof(int));
        for (size_t bi = 0; bi < cfg->num; bi++) {
            for (size_t ii = cfg->blocks[bi].start; ii < cfg->blocks[bi].end; ii++)
                inst_blk[ii] = (int)bi;
        }
    }

    /* Track spill costs for eviction decisions. */
    int *def_at = build_def_index(fn);
    int *spill_cost = xmalloc(n * sizeof(int));
    for (int v = 0; v < n; v++)
        spill_cost[v] = compute_spill_cost(v, liv, cfg, fn, def_at,
                                           inst_blk, block_freq);
    /* Two or more COPY defs and nothing else is a loop phi (including
     * unrolled/tail-duplicated loops with preheader + main + remainder defs).
     * For >=3 COPY defs, require at least one COPY def at a strictly higher
     * block frequency than another (preheader + loop backedge), so an outer
     * if-diamond phi does not steal registers from an inner loop. */
    if (ra_o1_mode && fn && n > 0) {
        int *ndef = xmalloc((size_t)n * sizeof(int));
        int *min_f = xmalloc((size_t)n * sizeof(int));
        int *max_f = xmalloc((size_t)n * sizeof(int));
        for (int v = 0; v < n; v++) { ndef[v] = 0; min_f[v] = 0x7fffffff; max_f[v] = -1; }
        /* Boost loop-carried variables (defined outside a loop and updated
         * inside it via IR_COPY or in-place ALU such as countdown IR_SUB). */
        for (size_t ii = 0; ii < fn->insts.len; ii++) {
            int d = fn->insts.data[ii].dst;
            if (d < 0 || d >= n || ir_op_vec_store(fn->insts.data[ii].op)) continue;
            ndef[d]++;
            int f = (inst_blk && block_freq) ? block_freq[inst_blk[ii]] : 1;
            if (f < min_f[d]) min_f[d] = f;
            if (f > max_f[d]) max_f[d] = f;
        }
        for (int v = 0; v < n; v++) {
            if ((ndef[v] == 2 || (ndef[v] >= 3 && max_f[v] > min_f[v]))
                && max_f[v] > BR_PROB_BASE) {
                int64_t base = (int64_t)spill_cost[v] + freq_weight(max_f[v]);
                if (base >= 8) {
                    int64_t c = base * 32;
                    spill_cost[v] = c > 0x3fffffff ? 0x3fffffff : (int)c;
                }
            }
        }
        free(ndef);
        free(min_f);
        free(max_f);
    }
    /* At -O1 on x86-64, single-def ADD(base, const) field pointers whose every
     * use is a scalar LOAD_PTR/STORE_PTR are folded into [base + disp] by
     * codegen and never materialized; give them minimal spill cost so they
     * never evict real loop values. */
    if (ra_o1_mode && fn && target_current()->arch == TARGET_ARCH_X86_64) {
        char *gep_cand = xmalloc((size_t)(n ? n : 1));
        int *dc = xmalloc((size_t)(n ? n : 1) * sizeof(int));
        memset(gep_cand, 0, (size_t)(n ? n : 1));
        memset(dc, 0, (size_t)(n ? n : 1) * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst >= 0 && in->dst < n && !ir_op_vec_store(in->op))
                dc[in->dst]++;
            if (in->op == IR_CALL) {
                if (in->b >= 0 && in->b < n) dc[in->b]++;
                if (in->c >= 0 && in->c < n) dc[in->c]++;
                if (in->d >= 0 && in->d < n) dc[in->d]++;
            } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < n) {
                dc[in->c]++;
            }
        }
        for (int v = 0; v < n; v++) {
            if (dc[v] != 1 || def_at[v] < 0) continue;
            const IRInst *d = &fn->insts.data[def_at[v]];
            if (d->is_float || d->width != 8) continue;
            if (d->op == IR_ADD) {
                IRValue base = -1, c = -1;
                if (d->b >= 0 && d->b < n && dc[d->b] == 1 && def_at[d->b] >= 0
                    && fn->insts.data[def_at[d->b]].op == IR_CONST
                    && !fn->insts.data[def_at[d->b]].is_float
                    && ra_imm_fits_i32(fn->insts.data[def_at[d->b]].imm)) {
                    base = d->a; c = d->b;
                } else if (d->a >= 0 && d->a < n && dc[d->a] == 1 && def_at[d->a] >= 0
                           && fn->insts.data[def_at[d->a]].op == IR_CONST
                           && !fn->insts.data[def_at[d->a]].is_float
                           && ra_imm_fits_i32(fn->insts.data[def_at[d->a]].imm)) {
                    base = d->b; c = d->a;
                }
                if (base >= 0 && base < n && c >= 0 && dc[base] == 1) {
                    gep_cand[v] = 1;
                    continue;
                }
                /* Also mark sole-use adjacent ADD(base, scaled_idx) SIB addresses
                 * folded into (%base, %idx, scale) at scalar LOAD_PTR/STORE_PTR
                 * so dead folded SIB temps never evict live row pointers. */
                if (liv[v].num_uses != 1
                    || liv[v].use_points[0] != def_at[v] + 1)
                    continue;
                for (int side = 0; side < 2; side++) {
                    IRValue sidx = side ? d->a : d->b;
                    IRValue sbase = side ? d->b : d->a;
                    if (sidx < 0 || sidx >= n || sbase < 0 || sbase >= n) continue;
                    if (dc[sidx] != 1 || def_at[sidx] < 0) continue;
                    const IRInst *sd = &fn->insts.data[def_at[sidx]];
                    if (sd->op == IR_SHL && !sd->is_float && sd->b >= 0 && sd->b < n
                        && dc[sd->b] == 1 && def_at[sd->b] >= 0
                        && fn->insts.data[def_at[sd->b]].op == IR_CONST) {
                        int64_t sh = fn->insts.data[def_at[sd->b]].imm;
                        if (sh >= 1 && sh <= 3) { gep_cand[v] = 1; break; }
                    } else if (sd->op == IR_MUL && !sd->is_float) {
                        int64_t f = 0;
                        if (sd->b >= 0 && sd->b < n && dc[sd->b] == 1 && def_at[sd->b] >= 0
                            && fn->insts.data[def_at[sd->b]].op == IR_CONST)
                            f = fn->insts.data[def_at[sd->b]].imm;
                        else if (sd->a >= 0 && sd->a < n && dc[sd->a] == 1 && def_at[sd->a] >= 0
                                 && fn->insts.data[def_at[sd->a]].op == IR_CONST)
                            f = fn->insts.data[def_at[sd->a]].imm;
                        if (f == 2 || f == 4 || f == 8) { gep_cand[v] = 1; break; }
                    }
                }
            }
        }
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE
                || in->op == IR_ADDR)
                continue;
            int a_ok = ((in->op == IR_LOAD_PTR || in->op == IR_STORE_PTR)
                        && (in->width == 1 || in->width == 2 || in->width == 4 || in->width == 8)
                        && !(in->op == IR_LOAD_PTR && value_is_ld(fn, in->dst))
                        && !(in->op == IR_STORE_PTR && value_is_ld(fn, in->b)));
            if (in->a >= 0 && in->a < n && !a_ok) gep_cand[in->a] = 0;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < n)
                gep_cand[in->b] = 0;
            if (ir_op_vec_store(in->op) && in->dst >= 0 && in->dst < n)
                gep_cand[in->dst] = 0;
            if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2) {
                if (in->c >= 0 && in->c < n) gep_cand[in->c] = 0;
                if (in->op == IR_RETURN && in->d >= 0 && in->d < n) gep_cand[in->d] = 0;
            }
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < n)
                    gep_cand[in->call_callee] = 0;
                for (int kk = 0; kk < in->call_nargs; kk++) {
                    IRValue av = in->call_args[kk];
                    if (av >= 0 && av < n) gep_cand[av] = 0;
                }
            }
        }
        for (int v = 0; v < n; v++) {
            if (gep_cand[v]) spill_cost[v] = 1;
        }
        free(gep_cand);
        free(dc);
    }
    /* def_at / inst_blk stay alive through outgoing ABI prefs
     * (confined-to-call-block / remat checks below), then freed. */

    /* O1 biased coloring metadata: copy-affinity pairs, 2-addr ALU affinity, & ABI param hints. */
    InterfGraph copy_aff;
    copy_aff.nodes = NULL;
    copy_aff.n = 0;
    InterfGraph alu_aff;
    alu_aff.nodes = NULL;
    alu_aff.n = 0;
    int *pref_color = NULL;
    if (fn) { /* pref colors at -O0 too */
        ig_init(&copy_aff, n);
        ig_init(&alu_aff, n);
        pref_color = xmalloc((size_t)(n ? n : 1) * sizeof(int));
        for (int v = 0; v < n; v++) pref_color[v] = -1;

        int *aff_def = build_def_index(fn);
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            int is_narrow_ext = ((in->op == IR_SEXT || in->op == IR_ZEXT)
                                 && in->a >= 0 && in->a < n && aff_def[in->a] >= 0
                                 && (fn->insts.data[aff_def[in->a]].op == IR_LOAD_PTR
                                     || fn->insts.data[aff_def[in->a]].op == IR_LOAD)
                                 && fn->insts.data[aff_def[in->a]].width <= 2);
            /* Width-4 ZEXT of BAND/BOR/BXOR (i&3 → SIB index): glue onto
             * the AND so isel writes the index home directly — no
             * mov %and,%idx.  Broader ZEXT affinity bloated sync CS saves. */
            int is_zext_aff = 0;
            if ((in->op == IR_ZEXT || in->op == IR_SEXT) && (int)in->imm == 4
                && in->a >= 0 && in->a < n && aff_def[in->a] >= 0) {
                IROpcode aop = fn->insts.data[aff_def[in->a]].op;
                if (aop == IR_BAND || aop == IR_BOR || aop == IR_BXOR)
                    is_zext_aff = 1;
            }
            /* Same-width or narrowing TRUNC is a copy/low-part move — coalesce. */
            int is_same_w_trunc = (in->op == IR_TRUNC && in->width > 0
                                   && in->width <= (int)in->imm);
            if ((in->op == IR_COPY || is_narrow_ext || is_zext_aff || is_same_w_trunc)
                && in->dst >= 0 && in->dst < n
                && in->a >= 0 && in->a < n && in->dst != in->a
                && value_in_class(fn, in->dst, float_class, cls->exclude_16byte_ld)
                && value_in_class(fn, in->a, float_class, cls->exclude_16byte_ld)) {
                ig_add_edge(&copy_aff, in->dst, in->a);
            } else if (target_current()->arch == TARGET_ARCH_X86_64
                       && in->dst >= 0 && in->dst < n
                       && value_in_class(fn, in->dst, float_class, cls->exclude_16byte_ld)) {
                int is_two_addr = (in->op == IR_ADD || in->op == IR_SUB
                                   || in->op == IR_MUL || in->op == IR_BAND
                                   || in->op == IR_BOR || in->op == IR_BXOR
                                   || in->op == IR_SHL || in->op == IR_SHR
                                   || in->op == IR_ROL || in->op == IR_SELECT
                                   || in->op == IR_FADD || in->op == IR_FSUB
                                   || in->op == IR_FMUL || in->op == IR_FDIV);
                int is_comm = (in->op == IR_ADD || in->op == IR_MUL
                               || in->op == IR_BAND || in->op == IR_BOR
                               || in->op == IR_BXOR || in->op == IR_SELECT
                               || in->op == IR_FADD || in->op == IR_FMUL);
                if (is_two_addr) {
                    if (in->a >= 0 && in->a < n && in->a != in->dst
                        && value_in_class(fn, in->a, float_class, cls->exclude_16byte_ld))
                        ig_add_edge(&alu_aff, in->dst, in->a);
                    if (is_comm && in->b >= 0 && in->b < n && in->b != in->dst
                        && value_in_class(fn, in->b, float_class, cls->exclude_16byte_ld))
                        ig_add_edge(&alu_aff, in->dst, in->b);
                }
            }
        }
        free(aff_def);

        /* SELECT: glue to true arm only when an ALU consumes it (ccp-style
         * xor after select).  Pure COPY-to-phi uses keep false/phi affinity
         * from alu_aff (jump-thread cmove into acc). */
        {
            int *sdc = xmalloc((size_t)(n ? n : 1) * sizeof(int));
            memset(sdc, 0, (size_t)(n ? n : 1) * sizeof(int));
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->dst >= 0 && in->dst < n) sdc[in->dst]++;
            }
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_SELECT || in->is_float) continue;
                int u = in->dst, ta = in->a, fb = in->b;
                if (u < 0 || u >= n || ta < 0 || ta >= n) continue;
                if (sdc[ta] != 1) continue;
                int false_phi = (fb >= 0 && fb < n && sdc[fb] >= 2);
                if (!false_phi) continue;
                int alu = 0;
                for (size_t j = 0; j < fn->insts.len && !alu; j++) {
                    const IRInst *uinst = &fn->insts.data[j];
                    int hit = (uinst->a == u)
                        || (uinst->op != IR_CBR && uinst->op != IR_CALL
                            && uinst->op != IR_ASM && uinst->b == u);
                    if (!hit) continue;
                    if (uinst->op == IR_BXOR || uinst->op == IR_BAND
                        || uinst->op == IR_BOR || uinst->op == IR_ADD
                        || uinst->op == IR_SHL || uinst->op == IR_SHR)
                        alu = 1;
                }
                if (!alu) continue;
                if (!value_in_class(fn, u, float_class, cls->exclude_16byte_ld))
                    continue;
                if (!value_in_class(fn, ta, float_class, cls->exclude_16byte_ld))
                    continue;
                ig_add_edge(&copy_aff, u, ta);
            }
            free(sdc);
        }

        /* ABI incoming register preferences for IR_PARAM. */
        int gp_idx = 0, fp_idx = 0;
        static const int sysv_gp_regs[6] = {
            REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9
        };
        static const int win_gp_regs[4] = {
            REG_RCX, REG_RDX, REG_R8, REG_R9
        };
        int is_win = (target_current()->os == TOS_WINDOWS);
        int is_x86 = (target_current()->arch == TARGET_ARCH_X86_64);
        int is_a64 = (target_current()->arch == TARGET_ARCH_ARM64);
        for (size_t i = 0; i < fn->insts.len && fn->insts.data[i].op == IR_PARAM; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->force_stack || in->dst < 0 || in->dst >= n) continue;
            int is_f = value_is_float_class(fn, in->dst);
            if (is_f) {
                if (is_x86 && !value_is_ld(fn, in->dst)) {
                    int lim = is_win ? 4 : 8;
                    int ridx = is_win ? (gp_idx + fp_idx) : fp_idx;
                    if (float_class && ridx < lim)
                        pref_color[in->dst] = find_color_for_reg(cls, ridx);
                    fp_idx++;
                } else if (is_a64) {
                    if (float_class && fp_idx < 8)
                        pref_color[in->dst] = find_color_for_reg(cls, A64_V0 + fp_idx);
                    fp_idx++;
                }
            } else {
                if (is_x86) {
                    if (is_win) {
                        int slot = gp_idx + fp_idx;
                        if (!float_class && slot < 4)
                            pref_color[in->dst] = find_color_for_reg(cls, win_gp_regs[slot]);
                    } else {
                        if (!float_class && gp_idx < 6)
                            pref_color[in->dst] = find_color_for_reg(cls, sysv_gp_regs[gp_idx]);
                    }
                    gp_idx++;
                } else if (is_a64) {
                    if (!float_class && gp_idx < 8)
                        pref_color[in->dst] = find_color_for_reg(cls, A64_X0 + gp_idx);
                    gp_idx++;
                }
            }
        }
        /* Outgoing SysV/Win GP call-arg preferences (combine_stack,
         * gated CONST).  Value must DIE at this call (not live across it —
         * that caused reorder/shrink_wrap rsi/rdi shuffles) and its live
         * range must not be a loop-carried accumulator that only becomes a
         * call arg after the loop (preferring rsi then inserts a per-trip
         * copy; one exit mov is cheaper). */
        if (is_x86 && !float_class) {
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_CALL || !in->call_args) continue;
                int ng = 0, nf = 0;
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue av = in->call_args[k];
                    if (av < 0 || av >= n) continue;
                    unsigned char flags = (in->call_arg_on_stack
                                           && in->call_arg_on_stack[k])
                                          ? in->call_arg_on_stack[k] : 0;
                    int is_f = value_is_float_class(fn, av);
                    int is_ldv = value_is_ld(fn, av);
                    int on_stack = 0;
                    if (flags || is_ldv)
                        on_stack = 1;
                    else if (is_win) {
                        int slot = ng + nf;
                        if (is_f) {
                            if (slot >= 4) on_stack = 1;
                            else nf++;
                        } else {
                            if (slot >= 4) on_stack = 1;
                            else ng++;
                        }
                    } else if (is_f) {
                        if (nf >= 8) on_stack = 1;
                        else nf++;
                    } else {
                        if (ng >= 6) on_stack = 1;
                        else ng++;
                    }
                    if (on_stack || is_f || is_ldv) continue;
                    int slot = ng - 1;
                    if (pref_color[av] >= 0) continue;
                    /* Last use must be at this call — no later use, and not
                     * live across any other call (forbid already marks CS). */
                    if (!liv || av >= n) continue;
                    if (liv[av].live_end != (int)i) continue;
                    if (forbid_mask[av] & cls->caller_saved) continue;
                    /* Do not pull loop-carried values into rsi/rdi just so a
                     * post-loop printf can find them there: that forces a
                     * copy every iteration.  Prefer only when the live
                     * range stays inside the call's block (combine_stack
                     * lea→arg), or the arg is a rematerializable CONST
                     * whose sole use is this call (gated(0) → mov $0,%edi).
                     * Never prefer GADDR/GADDR_TLS: codegen remats sole-use
                     * format strings into the ABI reg at the call; giving
                     * them a pref lets ABI-first + reserved park rdi for the
                     * whole function and pushes loop code into rbx/rax
                     * staging (strength/store_motion regressions). */
                    {
                        if (def_at[av] >= 0) {
                            IROpcode dop = fn->insts.data[def_at[av]].op;
                            if (dop == IR_GADDR || dop == IR_GADDR_TLS)
                                continue;
                        }
                        int confined = 0;
                        if (inst_blk && cfg && (size_t)i < fn->insts.len) {
                            int cb = inst_blk[i];
                            if (cb >= 0 && (size_t)cb < cfg->num) {
                                int bs = (int)cfg->blocks[cb].start;
                                int be = (int)cfg->blocks[cb].end;
                                if (liv[av].live_start >= bs
                                    && liv[av].live_end < be)
                                    confined = 1;
                            }
                        }
                        if (!confined) {
                            int ok_remat = 0;
                            if (def_at[av] >= 0 && liv[av].num_uses == 1) {
                                IROpcode dop = fn->insts.data[def_at[av]].op;
                                if (dop == IR_CONST
                                    && !fn->insts.data[def_at[av]].is_float)
                                    ok_remat = 1;
                            }
                            if (!ok_remat) continue;
                        }
                    }
                    int reg = is_win
                        ? (slot < 4 ? win_gp_regs[slot] : -1)
                        : (slot < 6 ? sysv_gp_regs[slot] : -1);
                    if (reg < 0) continue;
                    int col = find_color_for_reg(cls, reg);
                    if (col < 0) continue;
                    if (forbid_mask[av] & (1u << col)) continue;
                    pref_color[av] = col;
                }
            }
            /* CONST sole-use call args may still prefer (gated(0)); GADDR
             * prefs are rejected above so format strings do not claim rdi. */
        }
    }

    /* Drop ABI prefs that forbid_mask rejects (live across calls). */
    if (pref_color) {
        for (int v = 0; v < n; v++) {
            int pc = pref_color[v];
            if (pc >= 0 && (forbid_mask[v] & (1u << pc)))
                pref_color[v] = -1;
        }
    }
    free(def_at);
    branch_profile_free(&bp);
    block_freq = NULL;
    free(inst_blk);
    def_at = NULL;
    inst_blk = NULL;

    /* Coalesce-vars (gcc -ftree-coalesce-vars shape): union copy-related
     * values whose live ranges do not interfere, then color each group
     * with one color when conflict-free.  The soft affinity below only
     * helps when the peer was colored first; the group color persists
     * regardless of coloring order.  Merge is skipped for interfering
     * pairs and for conflicting ABI prefs; per-node used-mask checks at
     * assignment keep every member conflict-free even for transitive
     * groups (a member whose group color is taken by its own neighbor
     * simply colors independently). */
    int *coal_parent = NULL;
    int *coal_color = NULL;
    if (ra_o1_mode && opt_pass_flag_enabled(OPT_PF_TREE_COALESCE_VARS) && n > 0 && pref_color) {
        coal_parent = xmalloc((size_t)n * sizeof(int));
        coal_color = xmalloc((size_t)n * sizeof(int));
        for (int v = 0; v < n; v++) {
            coal_parent[v] = v;
            coal_color[v] = -1;
        }
        for (int u = 0; u < n; u++) {
            for (size_t ei = 0; ei < copy_aff.nodes[u].degree; ei++) {
                int v = copy_aff.nodes[u].neighbors[ei];
                if (v <= u || v >= n) continue;
                if (pref_color[u] >= 0 && pref_color[v] >= 0
                    && pref_color[u] != pref_color[v])
                    continue;
                int interf = 0;
                for (size_t ej = 0; ej < g->nodes[u].degree; ej++)
                    if (g->nodes[u].neighbors[ej] == v) { interf = 1; break; }
                if (interf) continue;
                int ru = u, rv = v;
                while (coal_parent[ru] != ru) ru = coal_parent[ru];
                while (coal_parent[rv] != rv) rv = coal_parent[rv];
                if (ru != rv) coal_parent[rv] = ru;
            }
        }
    }

    /* color = -1 means "not yet assigned / spilled pending decision"
     * We use -2 to mean "spilled" */
    for (int v = 0; v < n; v++) colors[v] = -1;

    int next_spill = 0;

    /* Color ABI-preferred values first so a printf 2nd arg claims rsi
     * before a short-lived lea/xor temp does. */
    const int *color_order = order;
    int *pref_first = NULL;
    if (pref_color && n > 0) {
        pref_first = xmalloc((size_t)n * sizeof(int));
        int np = 0, nq = 0;
        /* Pass 1: values with a pref, in MCS order. */
        for (int i = 0; i < n; i++) {
            int v = order[i];
            if (pref_color[v] >= 0) pref_first[np++] = v;
        }
        nq = np;
        for (int i = 0; i < n; i++) {
            int v = order[i];
            if (pref_color[v] < 0) pref_first[nq++] = v;
        }
        color_order = pref_first;
    }

    for (int i = 0; i < n; i++) {
        int v = color_order[i];
        if (ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
            && ra_pinned_alloca_skip[v]) {
            colors[v] = -2;
            int need_xmm_slot = float_class && fn && value_is_float_class(fn, v)
                                && fn->value_width && v < fn->value_meta_cap
                                && fn->value_width[v] <= 8;
            spill_slots[v] = need_xmm_slot ? next_spill++ : -1;
            continue;
        }
        if (g->nodes[v].degree == 0 && liv[v].num_uses == 0 && liv[v].def_point < 0) {
            /* Unused value — don't waste a register. */
            colors[v] = -2;
            spill_slots[v] = next_spill++;
            continue;
        }

        /* Find which colors are used by already-colored neighbors, plus
         * any colors this value has been forbidden from. */
        uint32_t used = forbid_mask[v];
        for (size_t j = 0; j < g->nodes[v].degree; j++) {
            int w = g->nodes[v].neighbors[j];
            if (colors[w] >= 0 && colors[w] < k)
                used |= (1u << colors[w]);
        }

        /* Pick color: coalesced group color first, then ABI pref, then
         * copy/alu affinity, then first free — skipping colors still
         * wanted by an uncolored interfering ABI-pref neighbor. */
        int c = k;
        int coal_root = -1;
        if (coal_parent) {
            coal_root = v;
            while (coal_parent[coal_root] != coal_root)
                coal_root = coal_parent[coal_root];
            int gc = coal_color[coal_root];
            if (gc >= 0 && gc < k && !(used & (1u << gc)))
                c = gc;
        }
        if (pref_color) {
            if (pref_color[v] >= 0 && pref_color[v] < k
                && !(used & (1u << pref_color[v]))) {
                c = pref_color[v];
            }
            if (c == k) {
                for (size_t j = 0; j < copy_aff.nodes[v].degree; j++) {
                    int peer = copy_aff.nodes[v].neighbors[j];
                    int pc = colors[peer];
                    if (pc >= 0 && pc < k && !(used & (1u << pc))) {
                        c = pc;
                        break;
                    }
                }
            }
            if (c == k) {
                for (size_t j = 0; j < alu_aff.nodes[v].degree; j++) {
                    int peer = alu_aff.nodes[v].neighbors[j];
                    int pc = colors[peer];
                    if (pc >= 0 && pc < k && !(used & (1u << pc))) {
                        c = pc;
                        break;
                    }
                }
            }
        }
        if (c == k) {
            uint32_t reserved = 0;
            if (pref_color) {
                for (size_t j = 0; j < g->nodes[v].degree; j++) {
                    int w = g->nodes[v].neighbors[j];
                    if (colors[w] < 0 && pref_color[w] >= 0 && pref_color[w] < k)
                        reserved |= (1u << pref_color[w]);
                }
            }
            for (c = 0; c < k; c++)
                if (!(used & (1u << c)) && !(reserved & (1u << c))) break;
            if (c >= k) {
                for (c = 0; c < k; c++)
                    if (!(used & (1u << c))) break;
            }
        }

        if (c < k) {
            colors[v] = c;
            if (coal_parent && coal_root >= 0 && coal_color[coal_root] < 0)
                coal_color[coal_root] = c;
        } else if (ra_o1_mode) {
            /* Total-cost eviction: evicting multiple cheap disjoint temps is
             * strictly better than spilling a hot loop-carried variable. */
            int64_t evict_cost[32];
            int evict_cnt[32];
            for (int cc = 0; cc < k; cc++) {
                evict_cost[cc] = 0;
                evict_cnt[cc] = 0;
            }
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                int cw = colors[w];
                if (cw >= 0 && cw < k && !(forbid_mask[v] & (1u << cw))) {
                    evict_cost[cw] += spill_cost[w];
                    evict_cnt[cw]++;
                }
            }
            int best_c = -1;
            int64_t best_cost = (int64_t)spill_cost[v];
            for (int cc = 0; cc < k; cc++) {
                if (forbid_mask[v] & (1u << cc)) continue;
                if (evict_cnt[cc] == 0) continue;
                if (evict_cost[cc] < best_cost) {
                    best_cost = evict_cost[cc];
                    best_c = cc;
                }
            }
            if (best_c >= 0) {
                for (size_t j = 0; j < g->nodes[v].degree; j++) {
                    int w = g->nodes[v].neighbors[j];
                    if (colors[w] == best_c) {
                        colors[w] = -2;
                        spill_slots[w] = next_spill++;
                    }
                }
                colors[v] = best_c;
            } else {
                colors[v] = -2;
                spill_slots[v] = next_spill++;
            }
        } else {
            int color_count[32] = {0};
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                if (colors[w] >= 0 && colors[w] < k &&
                    !(forbid_mask[v] & (1u << colors[w])))
                    color_count[colors[w]]++;
            }
            int victim = -1, victim_cost = 0x7fffffff;
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                if (colors[w] < 0 || colors[w] >= k) continue;
                if (forbid_mask[v] & (1u << colors[w])) continue;
                if (color_count[colors[w]] != 1) continue;
                if (spill_cost[w] < victim_cost) {
                    victim = w;
                    victim_cost = spill_cost[w];
                }
            }

            if (victim >= 0 && victim_cost < spill_cost[v]) {
                colors[v] = colors[victim];
                colors[victim] = -2;
                spill_slots[victim] = next_spill++;
            } else {
                colors[v] = -2;
                spill_slots[v] = next_spill++;
            }
        }
    }

    /* Second-chance coloring for -O1: evictions above can free colors for
     * previously spilled vertices.  Re-try highest-cost spills first, then
     * compact spill slot indices so frame size stays tight. */
    if (ra_o1_mode && next_spill > 0) {
        int *spilled = xmalloc((size_t)(n ? n : 1) * sizeof(int));
        int nsp = 0;
        for (int v = 0; v < n; v++) {
            if (colors[v] != -2) continue;
            if (ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
                && ra_pinned_alloca_skip[v])
                continue;
            if (g->nodes[v].degree == 0 && liv[v].num_uses == 0
                && liv[v].def_point < 0)
                continue;
            spilled[nsp++] = v;
        }
        /* Insertion/selection sort by descending spill_cost (nsp is tiny). */
        for (int a = 0; a < nsp; a++) {
            int best = a;
            for (int b = a + 1; b < nsp; b++) {
                if (spill_cost[spilled[b]] > spill_cost[spilled[best]])
                    best = b;
            }
            if (best != a) {
                int tmp = spilled[a];
                spilled[a] = spilled[best];
                spilled[best] = tmp;
            }
        }
        int recovered = 0;
        for (int a = 0; a < nsp; a++) {
            int v = spilled[a];
            uint32_t used = forbid_mask[v];
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                if (colors[w] >= 0 && colors[w] < k)
                    used |= (1u << colors[w]);
            }
            int c = k;
            if (pref_color) {
                for (size_t j = 0; j < copy_aff.nodes[v].degree; j++) {
                    int peer = copy_aff.nodes[v].neighbors[j];
                    int pc = colors[peer];
                    if (pc >= 0 && pc < k && !(used & (1u << pc))) {
                        c = pc;
                        break;
                    }
                }
            }
            if (c == k) {
                for (c = 0; c < k; c++)
                    if (!(used & (1u << c))) break;
            }
            if (c < k) {
                colors[v] = c;
                spill_slots[v] = -1;
                recovered = 1;
            }
        }
        free(spilled);
        if (recovered) {
            next_spill = 0;
            for (int v = 0; v < n; v++) {
                if (colors[v] != -2) continue;
                if (ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
                    && ra_pinned_alloca_skip[v]) {
                    int need_xmm_slot = float_class && fn && value_is_float_class(fn, v)
                                        && fn->value_width && v < fn->value_meta_cap
                                        && fn->value_width[v] <= 8;
                    spill_slots[v] = need_xmm_slot ? next_spill++ : -1;
                    continue;
                }
                spill_slots[v] = next_spill++;
            }
        }
    }

    /* Post-coloring recolor pass for -O1: align copy-related values (e.g.
     * loop counter `i_next = i + 1; phi_i = COPY i_next`) onto the same color
     * whenever the interference graph and forbid_mask allow it. */
    if (pref_color && fn) {
        int *re_def = build_def_index(fn);
        for (int pass = 0; pass < 3; pass++) {
            int ch = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                int two_addr = in->op == IR_ADD || in->op == IR_SUB || in->op == IR_MUL
                            || in->op == IR_BAND || in->op == IR_BOR || in->op == IR_BXOR
                            || in->op == IR_SHL || in->op == IR_SHR || in->op == IR_ROL
                            || in->op == IR_FADD || in->op == IR_FSUB
                            || in->op == IR_FMUL || in->op == IR_FDIV;
                int comm = in->op == IR_ADD || in->op == IR_MUL
                        || in->op == IR_BAND || in->op == IR_BOR || in->op == IR_BXOR
                        || in->op == IR_FADD || in->op == IR_FMUL;
                /* ZEXT i32→i64 after BAND/BOR/BXOR: pure rename onto the
                 * AND home (SIB index).  Do not recolor every ZEXT — that
                 * pulled extra CS saves in sync. */
                int copyish = (in->op == IR_COPY);
                if (!copyish && in->op == IR_ZEXT && (int)in->imm == 4
                    && in->a >= 0 && in->a < n && re_def && re_def[in->a] >= 0) {
                    IROpcode aop = fn->insts.data[re_def[in->a]].op;
                    if (aop == IR_BAND || aop == IR_BOR || aop == IR_BXOR)
                        copyish = 1;
                }
                if (!copyish && !two_addr) continue;
                int u = in->dst, w = in->a;
                if (u < 0 || u >= n || w < 0 || w >= n || u == w) continue;
                int cu = colors[u], cw = colors[w];
                if (two_addr) {
                    /* 2-address ALU: overwrite the dying operand in place.
                     * Only move the result onto an operand color. */
                    if (cu < 0) continue;
                    int fp_two = (in->op == IR_FADD || in->op == IR_FSUB
                                  || in->op == IR_FMUL || in->op == IR_FDIV);
                    /* Already in place on a register operand: do not move the
                     * result onto the other operand (a folded float constant
                     * can still carry a color and would insert a copy). */
                    int peers[2];
                    int np = 0;
                    if (cw >= 0 && cw != cu) peers[np++] = w;
                    if (comm && in->b >= 0 && in->b < n && in->b != u) {
                        int cb = colors[in->b];
                        if (cb >= 0 && cb != cu) peers[np++] = in->b;
                    }
                    if (fp_two && re_def) {
                        int kept = 0;
                        for (int p = 0; p < np; p++) {
                            int peer = peers[p];
                            if (peer >= 0 && re_def[peer] >= 0
                                && fn->insts.data[re_def[peer]].op == IR_CONST)
                                continue;
                            peers[kept++] = peer;
                        }
                        np = kept;
                    }
                    /* Prefer a dying BAND/ADD lhs over a COPY-affinity pref
                     * that glued the result onto a multi-def phi (ifconv:
                     * avoid `mov phi, and; xor phi, b` — want `xor and, b`). */
                    int prefer_local = (in->op == IR_BXOR || in->op == IR_BAND
                                        || in->op == IR_BOR || in->op == IR_ADD);
                    for (int p = 0; p < np; p++) {
                        int peer = peers[p];
                        int cp = colors[peer];
                        if (cp < 0 || (forbid_mask[u] & (1u << cp))) continue;
                        int ok = 1;
                        for (size_t j = 0; j < g->nodes[u].degree; j++) {
                            if (colors[g->nodes[u].neighbors[j]] == cp) { ok = 0; break; }
                        }
                        /* Do not 2-addr-clobber a color that still holds
                         * &global needed after this ADD (gcc ivsr: lea once,
                         * walk a copy; second loop reuses the lea). */
                        if (ok && liv && re_def
                            && (in->op == IR_ADD || in->op == IR_SUB)) {
                            for (int gv = 0; gv < n && ok; gv++) {
                                if (colors[gv] != cp || re_def[gv] < 0)
                                    continue;
                                IROpcode dop = fn->insts.data[re_def[gv]].op;
                                if (dop != IR_GADDR && dop != IR_FADDR
                                    && dop != IR_ADDR)
                                    continue;
                                if (liv[gv].live_end > (int)i) ok = 0;
                            }
                        }
                        if (ok) {
                            if (pref_color[u] >= 0 && pref_color[u] == cu
                                && cp != cu
                                && !(prefer_local && peer == w))
                                continue;
                            colors[u] = cp; ch = 1; break;
                        }
                    }
                    continue;
                }
                if (cu < 0 || cw < 0 || cu == cw) continue;
                /* Try recoloring w -> cu first (keeps loop phi color stable). */
                if (!(forbid_mask[w] & (1u << cu))) {
                    int ok = 1;
                    for (size_t j = 0; j < g->nodes[w].degree; j++) {
                        if (colors[g->nodes[w].neighbors[j]] == cu) { ok = 0; break; }
                    }
                    if (ok) { colors[w] = cu; ch = 1; continue; }
                }
                /* Otherwise try recoloring u -> cw. */
                if (!(forbid_mask[u] & (1u << cw))) {
                    int ok = 1;
                    for (size_t j = 0; j < g->nodes[u].degree; j++) {
                        if (colors[g->nodes[u].neighbors[j]] == cw) { ok = 0; break; }
                    }
                    if (ok) { colors[u] = cw; ch = 1; }
                }
            }
            if (!ch) break;
        }
        /* Split: if &global shares a color with a 2-addr ADD/SUB that
         * overwrites it while &global is still live later, move the ADD
         * result off that color (keep the lea for the later loop). */
        if (liv) {
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_ADD && in->op != IR_SUB) continue;
                int u = in->dst;
                if (u < 0 || u >= n || colors[u] < 0) continue;
                int cu = colors[u];
                for (int gv = 0; gv < n; gv++) {
                    if (colors[gv] != cu || re_def[gv] < 0 || gv == u)
                        continue;
                    IROpcode dop = fn->insts.data[re_def[gv]].op;
                    if (dop != IR_GADDR && dop != IR_FADDR && dop != IR_ADDR)
                        continue;
                    if (liv[gv].live_end <= (int)i) continue;
                    /* Find a free color for the IV/add result class. */
                    uint32_t used = forbid_mask[u];
                    for (size_t j = 0; j < g->nodes[u].degree; j++) {
                        int w = g->nodes[u].neighbors[j];
                        if (colors[w] >= 0 && colors[w] < k)
                            used |= (1u << colors[w]);
                    }
                    used |= (1u << cu); /* keep GADDR's color */
                    int nc = -1;
                    for (int c = 0; c < k; c++)
                        if (!(used & (1u << c))) { nc = c; break; }
                    if (nc < 0) continue;
                    colors[u] = nc;
                    break;
                }
            }
        }
        free(re_def);
    }

        /* SELECT coloring for cmov shape:
     * - Sole use is COPY into a multi-def phi (jump-thread): keep/result
     *   on the false/phi home → cmove into acc, no trailing mov.
     * - Used by an ALU then COPYed to a phi (ccp xor): recolor onto the
     *   single-def true arm → cmovne into lea, phi free for the xor. */
    if (pref_color && fn) {
        int *sdc = xmalloc((size_t)(n ? n : 1) * sizeof(int));
        memset(sdc, 0, (size_t)(n ? n : 1) * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst >= 0 && in->dst < n) sdc[in->dst]++;
        }
        int *sdef = build_def_index(fn);
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op != IR_SELECT || in->is_float) continue;
            int u = in->dst, ta = in->a, fb = in->b;
            if (u < 0 || u >= n || ta < 0 || ta >= n) continue;
            if (sdc[ta] != 1) continue;
            int false_phi_tied = (fb >= 0 && fb < n && sdc[fb] >= 2);
            if (!false_phi_tied && fb >= 0 && fb < n && sdc[fb] == 1
                && sdef[fb] >= 0) {
                const IRInst *fd = &fn->insts.data[sdef[fb]];
                if (fd->op == IR_ADD && !fd->is_float) {
                    if ((fd->a >= 0 && fd->a < n && sdc[fd->a] >= 2)
                        || (fd->b >= 0 && fd->b < n && sdc[fd->b] >= 2))
                        false_phi_tied = 1;
                }
            }
            if (!false_phi_tied) continue;

            /* Classify uses of SELECT result. */
            int copy_phi = -1, alu_use = 0, other = 0;
            for (size_t j = 0; j < fn->insts.len; j++) {
                const IRInst *uinst = &fn->insts.data[j];
                int hit = (uinst->a == u);
                if (uinst->op != IR_CBR && uinst->op != IR_CALL
                    && uinst->op != IR_ASM && uinst->b == u)
                    hit = 1;
                if ((uinst->op == IR_SELECT || uinst->op == IR_RETURN || uinst->op == IR_VDDOT2)
                    && uinst->c == u)
                    hit = 1;
                if (!hit) continue;
                if (uinst->op == IR_COPY && uinst->dst >= 0 && uinst->dst < n
                    && sdc[uinst->dst] >= 2 && copy_phi < 0)
                    copy_phi = uinst->dst;
                else if (uinst->op == IR_BXOR || uinst->op == IR_BAND
                         || uinst->op == IR_BOR || uinst->op == IR_ADD
                         || uinst->op == IR_SUB || uinst->op == IR_SHL
                         || uinst->op == IR_SHR || uinst->op == IR_MUL)
                    alu_use = 1;
                else
                    other = 1;
            }

            int prefer_true = alu_use && !other;
            int prefer_phi = (copy_phi >= 0 && !alu_use && !other);
            if (!prefer_true && !prefer_phi) continue;

            int target_color = -1;
            if (prefer_true)
                target_color = colors[ta];
            else if (prefer_phi)
                target_color = colors[copy_phi];
            if (target_color < 0) continue;
            int cu = colors[u];
            if (cu < 0 || cu == target_color) continue;
            if (forbid_mask[u] & (1u << target_color)) continue;
            int ok = 1;
            for (size_t j = 0; j < g->nodes[u].degree; j++) {
                if (colors[g->nodes[u].neighbors[j]] == target_color) {
                    ok = 0; break;
                }
            }
            if (ok) colors[u] = target_color;
        }
        /* After SELECT leaves/occupies the phi, coalesce `phi = COPY t`
         * for post-select xor/shl temps (ccp) or the select itself. */
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *cp = &fn->insts.data[i];
            if (cp->op != IR_COPY) continue;
            int d = cp->dst, tv = cp->a;
            if (d < 0 || d >= n || tv < 0 || tv >= n) continue;
            if (sdc[d] < 2 || sdef[tv] < 0) continue;
            const IRInst *td = &fn->insts.data[sdef[tv]];
            if (td->op != IR_BXOR && td->op != IR_SHL && td->op != IR_ADD
                && td->op != IR_BOR && td->op != IR_BAND && td->op != IR_SELECT)
                continue;
            int cd = colors[d], ct = colors[tv];
            if (cd < 0 || ct < 0 || cd == ct) continue;
            if (forbid_mask[tv] & (1u << cd)) continue;
            int ok = 1;
            for (size_t j = 0; j < g->nodes[tv].degree; j++) {
                if (colors[g->nodes[tv].neighbors[j]] == cd) { ok = 0; break; }
            }
            if (ok) colors[tv] = cd;
        }
        free(sdef);
        free(sdc);
    }

    /* Prefer caller-saved colors when a value is not live across any call
     * (omit-fp loops: keep a/b/acc out of rbx so main stays `sub $0x8`
     * instead of `push %rbx`, matching gcc ifconv).  Prefer r8-r11/rdi
     * before rsi so the usual and-scratch stays available; rename every
     * value that shared the old CS color so phi+even-arm BAND stay glued. */
    if (ra_o1_mode && fn && !float_class && cls->caller_saved) {
        uint32_t cs = cls->caller_saved;
        /* Prefer higher caller-saved colors first (r11..r8, rdi, rsi). */
        int cs_prefs[32];
        int npref = 0;
        for (int cand = k - 1; cand >= 0; cand--) {
            if (cs & (1u << cand)) cs_prefs[npref++] = cand;
        }
        for (int v = 0; v < n; v++) {
            int c = colors[v];
            if (c < 0 || c >= k) continue;
            if (cs & (1u << c)) continue;
            if (forbid_mask[v] & cs) continue;
            uint32_t used = forbid_mask[v];
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                if (colors[w] >= 0 && colors[w] < k)
                    used |= (1u << colors[w]);
            }
            int nc = -1;
            for (int pi = 0; pi < npref; pi++) {
                int cand = cs_prefs[pi];
                if (used & (1u << cand)) continue;
                nc = cand;
                break;
            }
            if (nc < 0) continue;
            /* Move the whole color class c -> nc so coalesced copies follow. */
            int blocked = 0;
            for (int u = 0; u < n && !blocked; u++) {
                if (colors[u] != c) continue;
                if (forbid_mask[u] & (1u << nc)) { blocked = 1; break; }
                for (size_t j = 0; j < g->nodes[u].degree; j++) {
                    int w = g->nodes[u].neighbors[j];
                    if (colors[w] == nc) { blocked = 1; break; }
                }
            }
            if (blocked) continue;
            for (int u = 0; u < n; u++)
                if (colors[u] == c) colors[u] = nc;
        }
    }

/* Final bitwise 2-addr: after COPY affinity has glued a BXOR result
     * onto a phi, re-home it onto the dying lhs operand (BAND/imm) so
     * isel is `and; xor` without a setup mov into the phi (gcc ifconv).
     * Skip when the result already shares the other operand's color —
     * that is the accumulator form `acc ^= tmp` (store_imm_ptr), where
     * re-homing onto tmp yields `xor acc, tmp; mov tmp, acc` instead of
     * in-place `xor tmp, acc`. */
    if (pref_color && fn) {
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op != IR_BXOR && in->op != IR_BAND && in->op != IR_BOR)
                continue;
            int u = in->dst, w = in->a;
            if (u < 0 || u >= n || w < 0 || w >= n || u == w) continue;
            int cu = colors[u], cw = colors[w];
            if (cu < 0 || cw < 0 || cu == cw) continue;
            /* Already coalesced onto the long-lived peer (operand b). */
            if (in->b >= 0 && in->b < n && colors[in->b] == cu) continue;
            if (forbid_mask[u] & (1u << cw)) continue;
            int ok = 1;
            for (size_t j = 0; j < g->nodes[u].degree; j++) {
                if (colors[g->nodes[u].neighbors[j]] == cw) { ok = 0; break; }
            }
            if (ok) colors[u] = cw;
        }
    }

    /* Pull call-arg values onto their ABI color; swap with a sole blocker
     * that has no conflicting pref (format↔acc style deadlock). */
    if (pref_color && fn) {
        for (int pass = 0; pass < 6; pass++) {
            int ch = 0;
            for (int v = 0; v < n; v++) {
                int want = pref_color[v];
                int cur = colors[v];
                if (want < 0 || want >= k || cur < 0 || cur == want) continue;
                if (forbid_mask[v] & (1u << want)) continue;
                int blocker = -1, nblock = 0;
                for (size_t j = 0; j < g->nodes[v].degree; j++) {
                    int w = g->nodes[v].neighbors[j];
                    if (colors[w] == want) { blocker = w; nblock++; }
                }
                if (nblock == 0) { colors[v] = want; ch = 1; continue; }
                if (nblock != 1 || blocker < 0) continue;
                int bwant = pref_color[blocker];
                if (bwant >= 0 && bwant != cur) continue;
                if (forbid_mask[blocker] & (1u << cur)) continue;
                int ok = 1;
                for (size_t j = 0; j < g->nodes[blocker].degree; j++) {
                    int u = g->nodes[blocker].neighbors[j];
                    if (u != v && colors[u] == cur) { ok = 0; break; }
                }
                if (!ok) continue;
                colors[blocker] = cur;
                colors[v] = want;
                ch = 1;
            }
            if (!ch) break;
        }
        /* Coalesce COPY onto shared ABI pref when both ends prefer it. */
        for (int pass = 0; pass < 4; pass++) {
            int ch = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_COPY) continue;
                int u = in->dst, w = in->a;
                if (u < 0 || u >= n || w < 0 || w >= n) continue;
                int prefer = -1;
                if (pref_color[u] >= 0) prefer = pref_color[u];
                else if (pref_color[w] >= 0) prefer = pref_color[w];
                if (prefer < 0) continue;
                int ends[2] = { u, w };
                for (int ti = 0; ti < 2; ti++) {
                    int v = ends[ti];
                    if (colors[v] < 0 || colors[v] == prefer) continue;
                    if (forbid_mask[v] & (1u << prefer)) continue;
                    int ok = 1;
                    for (size_t j = 0; j < g->nodes[v].degree; j++) {
                        if (colors[g->nodes[v].neighbors[j]] == prefer) {
                            ok = 0; break;
                        }
                    }
                    if (!ok) continue;
                    colors[v] = prefer;
                    ch = 1;
                }
            }
            if (!ch) break;
        }
    }

    /* O1: sole-use call-arg ADD(param,imm) — uncolor + remat recipe later.
     * Param must stay colored so lea from its home is valid.
     * x86 only: the rematerialization recipe is ensure_reg's lea; cg64
     * has no remat=1 recipe, so on AArch64 uncolored ADD call args fell
     * through emit_call to frame_load(spill_off==0) == [x29]. */
    if (ra_o1_mode && !float_class && fn
        && target_current()->arch == TARGET_ARCH_X86_64) {
        int *ssa_def = ra_build_defs(fn);
        char *unique_def = ra_build_unique_def(fn);
        int demoted = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *ad = &fn->insts.data[j];
            if (ad->op != IR_ADD || ad->is_float || ad->dst < 0 || ad->dst >= n)
                continue;
            if (colors[ad->dst] < 0) continue;
            if (!unique_def[ad->dst]) continue;
            int has_imm = 0;
            IRValue base = -1;
            if (ad->b >= 0 && def_op_is(fn, ssa_def, ad->b, IR_CONST)
                && !fn->insts.data[ssa_def[ad->b]].is_float) {
                int64_t imm = fn->insts.data[ssa_def[ad->b]].imm;
                if (ra_imm_fits_i32(imm)) { has_imm = 1; base = ad->a; }
            } else if (ad->a >= 0 && def_op_is(fn, ssa_def, ad->a, IR_CONST)
                       && !fn->insts.data[ssa_def[ad->a]].is_float) {
                int64_t imm = fn->insts.data[ssa_def[ad->a]].imm;
                if (ra_imm_fits_i32(imm)) { has_imm = 1; base = ad->b; }
            }
            if (!has_imm || base < 0 || base >= n || ssa_def[base] < 0)
                continue;
            IRValue bcur = base;
            const IRInst *bd = &fn->insts.data[ssa_def[bcur]];
            for (int peel = 0; peel < 4 && bd->op == IR_COPY && bd->a >= 0
                 && bd->a < n && ssa_def[bd->a] >= 0 && unique_def[bd->a];
                 peel++) {
                bcur = bd->a;
                bd = &fn->insts.data[ssa_def[bcur]];
            }
            if (bd->op != IR_PARAM || bd->force_stack) continue;
            if (colors[bcur] < 0) continue; /* need live param home */
            int only_call = 1;
            for (size_t ui = 0; ui < fn->insts.len && only_call; ui++) {
                const IRInst *u = &fn->insts.data[ui];
                if (u->op == IR_ASM && u->call_args) {
                    for (int k = 0; k < u->call_nargs; k++)
                        if (u->call_args[k] == ad->dst) { only_call = 0; break; }
                    continue;
                }
                if (u->op == IR_CALL && u->call_args) {
                    int hit = 0;
                    for (int k = 0; k < u->call_nargs; k++)
                        if (u->call_args[k] == ad->dst) { hit = 1; break; }
                    if (hit) {
                        /* Special-cased builtins (__syscall, __builtin_*, etc.)
                         * load args via ensure_reg without call-arg remat. */
                        if (u->call_name && u->call_name[0] == '_'
                            && u->call_name[1] == '_')
                            only_call = 0;
                        continue;
                    }
                }
                if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                    continue;
                if (u->op != IR_ADDR && u->a == ad->dst) only_call = 0;
                else if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                         && u->b == ad->dst)
                    only_call = 0;
                else if ((u->op == IR_RETURN || u->op == IR_SELECT || u->op == IR_VDDOT2)
                         && u->c == ad->dst)
                    only_call = 0;
            }
            if (!only_call) continue;
            colors[ad->dst] = -2;
            spill_slots[ad->dst] = -1;
            demoted = 1;
        }
        if (demoted) {
            next_spill = 0;
            for (int v = 0; v < n; v++) {
                if (colors[v] != -2) continue;
                if (spill_slots[v] < 0) continue;
                spill_slots[v] = next_spill++;
            }
        }
        free(unique_def);
        free(ssa_def);
    }

    if (pref_first) free(pref_first);
    free(coal_parent);
    free(coal_color);
    if (pref_color) {
        ig_free(&copy_aff);
        ig_free(&alu_aff);
        free(pref_color);
    }
    /* Drop spill homes for SSA ids with no def and no use (holes left by
     * opt deletes).  They were still colored -2 and reserved a stack slot,
     * inflating omit-fp frames by 16B (slot+pad) on ifconv/ccp/forwprop. */
    if (fn) {
        char *live_id = xmalloc((size_t)n);
        memset(live_id, 0, (size_t)n);
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst >= 0 && in->dst < n) live_id[in->dst] = 1;
            if (in->op != IR_ADDR && in->a >= 0 && in->a < n) live_id[in->a] = 1;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < n)
                live_id[in->b] = 1;
            if ((in->op == IR_SELECT || in->op == IR_RETURN || in->op == IR_VDDOT2) && in->c >= 0
                && in->c < n)
                live_id[in->c] = 1;
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0
                    && in->call_callee < n)
                    live_id[in->call_callee] = 1;
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue a = in->call_args[k];
                    if (a >= 0 && a < n) live_id[a] = 1;
                }
            }
        }
        int compacted = 0;
        for (int v = 0; v < n; v++) {
            if (colors[v] != -2) continue;
            if (live_id[v]) continue;
            spill_slots[v] = -1;
            colors[v] = -1;
            compacted = 1;
        }
        free(live_id);
        if (compacted) {
            next_spill = 0;
            for (int v = 0; v < n; v++) {
                if (colors[v] != -2) continue;
                if (spill_slots[v] < 0) continue;
                spill_slots[v] = next_spill++;
            }
        }
    }
    /* Third-chance coloring for -O1: the post-coloring recolor passes above
     * (copy/2-addr coalescing, caller-saved preference, ABI prefs) move
     * colored values between registers and can leave a register unused by
     * every neighbor of a value that was spilled earlier.  Re-try spilled
     * values, highest spill cost first, against the final coloring. */
    if (ra_o1_mode && next_spill > 0 && fn) {
        int *spilled = xmalloc((size_t)(n ? n : 1) * sizeof(int));
        int nsp = 0;
        for (int v = 0; v < n; v++) {
            if (colors[v] != -2 || spill_slots[v] < 0) continue;
            if (ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
                && ra_pinned_alloca_skip[v])
                continue;
            spilled[nsp++] = v;
        }
        for (int a = 0; a < nsp; a++) {
            int best = a;
            for (int b = a + 1; b < nsp; b++) {
                if (spill_cost[spilled[b]] > spill_cost[spilled[best]])
                    best = b;
            }
            if (best != a) {
                int tmp = spilled[a];
                spilled[a] = spilled[best];
                spilled[best] = tmp;
            }
        }
        int recovered = 0;
        for (int a = 0; a < nsp; a++) {
            int v = spilled[a];
            uint32_t used = forbid_mask[v];
            for (size_t j = 0; j < g->nodes[v].degree; j++) {
                int w = g->nodes[v].neighbors[j];
                if (colors[w] >= 0 && colors[w] < k)
                    used |= (1u << colors[w]);
            }
            int c = k;
            for (c = 0; c < k; c++)
                if (!(used & (1u << c))) break;
            if (c == k) {
                /* 1-step neighbor recoloring: if every neighbor of v with
                 * color 'cand' can move to another free color, free 'cand'
                 * for v to eliminate the spill. */
                for (int cand = 0; cand < k && c == k; cand++) {
                    if (forbid_mask[v] & (1u << cand)) continue;
                    int nbrs[4], new_c[4], nn = 0, too_many = 0;
                    for (size_t j = 0; j < g->nodes[v].degree; j++) {
                        int w = g->nodes[v].neighbors[j];
                        if (colors[w] == cand) {
                            if (nn >= 4) { too_many = 1; break; }
                            nbrs[nn++] = w;
                        }
                    }
                    if (too_many || nn == 0) continue;
                    int all_ok = 1;
                    for (int m = 0; m < nn; m++) {
                        int w = nbrs[m];
                        uint32_t wu = forbid_mask[w] | (1u << cand);
                        for (size_t j = 0; j < g->nodes[w].degree; j++) {
                            int u = g->nodes[w].neighbors[j];
                            int cu = colors[u];
                            for (int p = 0; p < m; p++)
                                if (nbrs[p] == u) { cu = new_c[p]; break; }
                            if (cu >= 0 && cu < k)
                                wu |= (1u << cu);
                        }
                        int wc = -1;
                        for (int tc = 0; tc < k; tc++)
                            if (!(wu & (1u << tc))) { wc = tc; break; }
                        if (wc < 0) { all_ok = 0; break; }
                        new_c[m] = wc;
                    }
                    if (all_ok) {
                        for (int m = 0; m < nn; m++)
                            colors[nbrs[m]] = new_c[m];
                        c = cand;
                    }
                }
            }
            if (c < k) {
                colors[v] = c;
                spill_slots[v] = -1;
                recovered = 1;
            }
        }
        free(spilled);
        if (recovered) {
            next_spill = 0;
            for (int v = 0; v < n; v++) {
                if (colors[v] != -2 || spill_slots[v] < 0) continue;
                spill_slots[v] = next_spill++;
            }
        }
    }
    /* Colored values must not keep a leftover slot index of 0. */
    for (int v = 0; v < n; v++) {
        if (colors[v] >= 0 && spill_slots[v] >= 0)
            spill_slots[v] = -1;
    }
    *num_spills = next_spill;
    free(spill_cost);
}

/* ================================================================== */
/* Shared per-class allocation                                         */
/* ================================================================== */

/* Run the full allocation pipeline for one register class.  Values not
 * belonging to `float_class` are ignored (they belong to the other
 * class's run).  Returns NULL when the function has no values of the
 * target class — codegen treats a NULL result as "nothing of this class
 * to allocate". */
static RAResult *ra_alloc_class(const IRFunction *fn, int float_class,
                                const RegClass *cls) {
    int nv = fn->next_value_id;
    if (nv <= 0) return NULL;

    ra_set_pinned_alloca_skip(fn);

    /* Short-circuit: if the function has no values of this class, don't
     * bother building a graph.  Keeps ra_xmm NULL for int-only code. */
    {
        int any = 0;
        for (int v = 0; v < nv; v++) {
            if (value_in_class(fn, v, float_class, cls->exclude_16byte_ld)) { any = 1; break; }
        }
        if (!any) {
            ra_clear_pinned_alloca_skip();
            return NULL;
        }
    }

    LiveInfo *liv = compute_liveness(fn);
    if (!liv) {
        ra_clear_pinned_alloca_skip();
        return NULL;
    }

    /* Build CFG (for spill-cost loop-depth heuristic AND CFG-aware liveness). */
    CFG cfg;
    cfg_build(&cfg, &fn->insts);

    /* Build interference graph using CFG-aware backward walk — restricted
     * to values of the target class.  Correct across loop back edges. */
    InterfGraph g;
    uint32_t *forbid_mask = xmalloc(nv * sizeof(uint32_t));
    build_interf_graph_cfg(fn, &cfg, nv, &g, forbid_mask,
                            float_class, cls);

    /* Compute MCS ordering (reverse = PEO for chordal graph). */
    int *order = compute_mcs_order(&g);

    /* Greedy coloring (color = index into cls->regs). */
    int *colors = xmalloc(nv * sizeof(int));
    int *spill_slots = xmalloc(nv * sizeof(int));
    memset(spill_slots, 0, nv * sizeof(int));
    int num_spills = 0;
    greedy_color(&g, order, liv, &cfg, forbid_mask,
                 colors, spill_slots, &num_spills, cls, fn, float_class);

    /* Map color indices (0..cls->nregs-1) to the backend's native register
     * codes (x86 ModRM codes or A64 register numbers).  Values not in this
     * class get -1 (REG_NONE == A64_*_NONE), their real home being the
     * other class's result or a stack slot. */
    for (int v = 0; v < nv; v++) {
        if (!value_in_class(fn, v, float_class, cls->exclude_16byte_ld)) {
            colors[v] = REG_NONE;
        } else if (colors[v] >= 0 && colors[v] < cls->nregs) {
            colors[v] = cls->regs[colors[v]];
        } else {
            /* Spilled: keep color as-is (negative), spill_slot valid. */
        }
    }

    /* Integer constants are rematerialized (mov-imm) instead of occupying
     * a register or a spill slot, so a hot accumulator keeps the register. */
    unsigned char *remat = NULL;
    int64_t *remat_imm = NULL;
    int *remat_base = NULL;
    if (!float_class && fn) {
        int *def_at = build_def_index(fn);
        int any = 0;
        for (int v = 0; v < nv; v++) {
            if (colors[v] >= 0 || v >= fn->next_value_id) continue;
            int di = def_at[v];
            if (di < 0) continue;
            const IRInst *d = &fn->insts.data[di];
            if (d->op != IR_CONST || d->is_float || d->dst != v) continue;
            /* Pin-skipped CONSTs (ALU-imm + call remat) are not in class;
             * still give them a remat recipe so ensure_reg can mov $imm. */
            if (!value_in_class(fn, v, 0, cls->exclude_16byte_ld)
                && !(ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
                     && ra_pinned_alloca_skip[v]))
                continue;
            if (!remat) {
                remat = xmalloc((size_t)nv);
                remat_imm = xmalloc((size_t)nv * sizeof(int64_t));
                memset(remat, 0, (size_t)nv);
            }
            int w = d->width > 0 ? d->width : 8;
            if (w <= 4) {
                remat[v] = 4;
                remat_imm[v] = (int64_t)(uint32_t)d->imm;
            } else {
                remat[v] = 8;
                remat_imm[v] = d->imm;
            }
            spill_slots[v] = -1;
            any = 1;
        }
        free(def_at);
        if (any) {
            int nsp = 0;
            for (int v = 0; v < nv; v++) {
                if (colors[v] < 0 && spill_slots[v] >= 0
                    && value_in_class(fn, v, 0, cls->exclude_16byte_ld))
                    spill_slots[v] = nsp++;
            }
            num_spills = nsp;
        } else {
            free(remat);
            free(remat_imm);
            remat = NULL;
            remat_imm = NULL;
        }
    }

    /* Stack-incoming scalar PARAMs: rematerialize from the ABI incoming
     * slot (remat=3, remat_imm = conventional rbp+16+8*k).  Drops CS homes
     * and spill slots so omit-fp leaves can keep no frame (gcc sink9).
     * x86 only: the reload recipe (ensure_reg) and the slot arithmetic
     * are rbp-relative SysV/Win64 conventions.  On AArch64 the same code
     * wrongly treated params past the 6th as stack params (lim=6), left
     * them colorless and slotless, and cg64 homed them through
     * spill_off()==0 -- a store to [x29] over the saved frame record
     * (parse_trailing_qualifiers' vec_size param, Mach-O stage2 crash). */
    if (!float_class && fn && ra_o1_mode
        && target_current()->arch == TARGET_ARCH_X86_64) {
        int gp_i = 0, fp_i = 0;
        int is_win = (target_current()->os == TOS_WINDOWS);
        int stack_k = 0;
        int win_pos = 0;
        int any_sp = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *in = &fn->insts.data[j];
            if (in->op != IR_PARAM) break;
            if (in->dst < 0 || in->dst >= nv) continue;
            int is_f = value_is_float_class(fn, in->dst);
            int is_ld = value_is_ld(fn, in->dst);
            int on_stack = 0;
            int this_stack_off = 0;
            /* Windows incoming slots: register params occupy homes
             * [rbp+16+8*k] for k<4 and stack params continue at k>=4
             * (codegen.c stack_off).  Mirror that slot counter here:
             * the remat reload must use 16+8*win_pos, not a stack-only
             * index, or stack params reload from the shadow homes of
             * the register args (finish_specifiers' Parser* read from
             * [rbp+0x28] instead of [rbp+0x48] on PE). */
            if (in->force_stack || is_ld) {
                on_stack = 1;
            } else if (is_f) {
                int lim = is_win ? 4 : 8;
                int slot = is_win ? (gp_i + fp_i) : fp_i;
                if (slot >= lim) on_stack = 1;
                fp_i++;
            } else {
                int lim = is_win ? 4 : 6;
                int slot = is_win ? (gp_i + fp_i) : gp_i;
                if (slot >= lim) on_stack = 1;
                gp_i++;
            }
            /* MEMORY-class blobs (force_stack + alloca_bytes) and long
             * double occupy multiple eightbytes — match codegen.c's
             * stack_arg_idx advance or later scalar remats read inside
             * the blob (finish_specifiers Parser* at rbp+0x18 vs 0x80). */
            int nslots = 1;
            if (in->force_stack && in->alloca_bytes > 0) {
                nslots = (in->alloca_bytes + 7) / 8;
                if (nslots < 1) nslots = 1;
            } else if (is_ld) {
                nslots = 2; /* 16-byte ld slot */
            } else if (is_f && (in->width == 16 || in->width == 32 || in->width == 64)) {
                int vb = in->width;
                nslots = vb >= 64 ? 8 : vb >= 32 ? 4 : 2;
            }
            if (is_win) {
                if (j >= 4 && nslots > 1 && (win_pos % nslots))
                    win_pos += nslots - (win_pos % nslots);
                this_stack_off = 16 + 8 * win_pos;
                win_pos += (j < 4) ? 1 : nslots;
            } else if (on_stack) {
                /* 16-byte align for ld / wide vectors (codegen stack_idx_align). */
                if (nslots >= 2 && (stack_k & 1))
                    stack_k++;
                this_stack_off = 16 + 8 * stack_k;
                stack_k += nslots;
            }
            if (!on_stack || is_f || is_ld || in->force_stack) continue;
            if (!value_in_class(fn, in->dst, 0, cls->exclude_16byte_ld))
                continue;
            int v = in->dst;
            /* Already caller-saved with a real color: keep it. */
            if (colors[v] >= 0) {
                int native = colors[v];
                /* colors already mapped to native regs here? Check — this
                 * block runs AFTER native mapping. */
                int is_cs = (native == REG_RBX || native == REG_R12
                             || native == REG_R13 || native == REG_R14
                             || native == REG_R15 || native == REG_RBP);
                if (!is_cs) continue;
            }
            if (!remat) {
                remat = xmalloc((size_t)nv);
                remat_imm = xmalloc((size_t)nv * sizeof(int64_t));
                memset(remat, 0, (size_t)nv);
            }
            remat[v] = 3;
            remat_imm[v] = this_stack_off;
            colors[v] = -1;
            spill_slots[v] = -1;
            any_sp = 1;
        }
        if (any_sp) {
            int nsp = 0;
            for (int v = 0; v < nv; v++) {
                if (colors[v] < 0 && spill_slots[v] >= 0
                    && value_in_class(fn, v, 0, cls->exclude_16byte_ld))
                    spill_slots[v] = nsp++;
            }
            num_spills = nsp;
            {
                int slots = num_spills;
                if (slots % 2 != 0) slots++;
                /* stack_size recomputed below from num_spills — update now
                 * so later code sees the compacted count. */
                (void)slots;
            }
        }
    }

    /* ADD(param,imm) remat-only (demoted above): lea from param phys home.
     * x86 only, matching the demotion gate above. */
    if (!float_class && fn
        && target_current()->arch == TARGET_ARCH_X86_64) {
        int *def_at = build_def_index(fn);
        char *unique_def = ra_build_unique_def(fn);
        int any_add = 0;
        for (int v = 0; v < nv; v++) {
            if (colors[v] >= 0 || spill_slots[v] >= 0) continue;
            if (!value_in_class(fn, v, 0, cls->exclude_16byte_ld)) continue;
            int di = def_at[v];
            if (di < 0 || !unique_def[v]) continue;
            const IRInst *d = &fn->insts.data[di];
            if (d->op != IR_ADD || d->is_float || d->dst != v) continue;
            int64_t imm = 0;
            IRValue base = -1;
            if (d->b >= 0 && def_op_is(fn, def_at, d->b, IR_CONST)
                && !fn->insts.data[def_at[d->b]].is_float) {
                imm = fn->insts.data[def_at[d->b]].imm;
                if (!ra_imm_fits_i32(imm)) continue;
                base = d->a;
            } else if (d->a >= 0 && def_op_is(fn, def_at, d->a, IR_CONST)
                       && !fn->insts.data[def_at[d->a]].is_float) {
                imm = fn->insts.data[def_at[d->a]].imm;
                if (!ra_imm_fits_i32(imm)) continue;
                base = d->b;
            } else continue;
            if (base < 0 || base >= nv || def_at[base] < 0) continue;
            IRValue bcur = base;
            const IRInst *bd = &fn->insts.data[def_at[bcur]];
            for (int peel = 0; peel < 4 && bd->op == IR_COPY && bd->a >= 0
                 && bd->a < nv && def_at[bd->a] >= 0 && unique_def[bd->a];
                 peel++) {
                bcur = bd->a;
                bd = &fn->insts.data[def_at[bcur]];
            }
            if (bd->op != IR_PARAM || bd->force_stack) continue;
            if (colors[bcur] < 0) continue; /* phys home required */
            if (!remat) {
                remat = xmalloc((size_t)nv);
                remat_imm = xmalloc((size_t)nv * sizeof(int64_t));
                memset(remat, 0, (size_t)nv);
            }
            if (!remat_base) {
                remat_base = xmalloc((size_t)nv * sizeof(int));
                for (int i = 0; i < nv; i++) remat_base[i] = -1;
            }
            remat[v] = 1;
            remat_imm[v] = imm;
            remat_base[v] = bcur; /* PARAM SSA id; ensure_reg uses gp_home */
            any_add = 1;
        }
        free(unique_def);
        free(def_at);
        (void)any_add;
    }

    /* Spilled local IR_GADDR (x86-64 O1): rematerialize lea symb(%rip)
     * at each use instead of a spill slot.  Link-time constant in this TU;
     * TLS / extern-GOT stay spilled.  A prior spill-forward of the same
     * store+reload miscompiled when a call clobbered the home — remat
     * avoids that class of bug. */
    if (!float_class && fn && ra_o1_mode
        && target_current()->arch == TARGET_ARCH_X86_64) {
        int *def_at = build_def_index(fn);
        char *unique_def = ra_build_unique_def(fn);
        int any_ga = 0;
        for (int v = 0; v < nv; v++) {
            if (colors[v] >= 0) continue;
            /* Pinned-skip GADDRs (call-arg pinning) have no spill slot and
             * are out of class by construction; they still need the remat
             * recipe or ensure_reg leaves the dst register untouched. */
            int pinned_ga = ra_pinned_alloca_skip && v < ra_pinned_alloca_nv
                            && ra_pinned_alloca_skip[v];
            if (!pinned_ga && spill_slots[v] < 0) continue;
            if (!pinned_ga
                && !value_in_class(fn, v, 0, cls->exclude_16byte_ld))
                continue;
            if (remat && remat[v]) continue;
            int di = def_at[v];
            if (di < 0 || !unique_def[v]) continue;
            const IRInst *d = &fn->insts.data[di];
            if (d->op != IR_GADDR || !d->call_name || d->dst != v) continue;
            if (!ra_gaddr_local(d->call_name)) continue;
            if (!remat) {
                remat = xmalloc((size_t)nv);
                remat_imm = xmalloc((size_t)nv * sizeof(int64_t));
                memset(remat, 0, (size_t)nv);
            }
            if (!remat_base) {
                remat_base = xmalloc((size_t)nv * sizeof(int));
                for (int i = 0; i < nv; i++) remat_base[i] = -1;
            }
            remat[v] = 2;
            remat_imm[v] = 0;
            remat_base[v] = di;
            spill_slots[v] = -1;
            any_ga = 1;
        }
        free(unique_def);
        free(def_at);
        if (any_ga) {
            int nsp = 0;
            for (int v = 0; v < nv; v++) {
                if (colors[v] < 0 && spill_slots[v] >= 0
                    && value_in_class(fn, v, 0, cls->exclude_16byte_ld))
                    spill_slots[v] = nsp++;
            }
            num_spills = nsp;
        }
    }

    /* -fira-share-spill-slots / -fira-share-save-slots: general
     * interference-graph coloring over spilled values so non-interfering
     * ordinary spills (-fira-share-spill-slots) and call-crossing save slots
     * (-fira-share-save-slots) reuse stack slots, with copy-affinity
     * preference to eliminate spill-to-spill IR_COPYs. */
    int share_spill = opt_ira_share_spill_slots_enabled();
    int share_save = opt_ira_share_save_slots_enabled();
    if ((share_spill || share_save) && num_spills >= 2 && fn) {
        int *dedicated = xmalloc((size_t)nv * sizeof(int));
        int *spilled = xmalloc((size_t)nv * sizeof(int));
        char *in_spilled = xmalloc((size_t)nv);
        char *is_param = xmalloc((size_t)nv);
        memset(in_spilled, 0, (size_t)nv);
        memset(is_param, 0, (size_t)nv);
        int nded = 0, nsp = 0;
        for (int v = 0; v < nv; v++) {
            if (colors[v] >= 0 || spill_slots[v] < 0) continue;
            int is_save_slot = (cls->caller_saved != 0
                                && (forbid_mask[v] & cls->caller_saved) != 0);
            int allow_share = is_save_slot
                ? (share_save && g_opt_ira_share_spill_slots_override != 0)
                : share_spill;
            if (!value_in_class(fn, v, float_class, cls->exclude_16byte_ld)
                || !allow_share) {
                dedicated[nded++] = v;
            } else {
                spilled[nsp++] = v;
                in_spilled[v] = 1;
            }
        }
        if (nsp >= 2) {
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op == IR_PARAM && in->dst >= 0 && in->dst < nv)
                    is_param[in->dst] = 1;
            }
            int nsp_params = 0;
            for (int i = 0; i < nsp; i++) {
                if (is_param[spilled[i]]) nsp_params++;
            }

            /* Slot width for width-descending ordering and copy-affinity
             * compatibility (GP slots are uniform 8B; SIMD values carry
             * their scalar/vector byte width inside cls->spill_bytes). */
            int *wid = xmalloc((size_t)nv * sizeof(int));
            int *sdeg = xmalloc((size_t)nv * sizeof(int));
            int *span = xmalloc((size_t)nv * sizeof(int));
            memset(wid, 0, (size_t)nv * sizeof(int));
            memset(sdeg, 0, (size_t)nv * sizeof(int));
            memset(span, 0, (size_t)nv * sizeof(int));

            for (int i = 0; i < nsp; i++) {
                int u = spilled[i];
                int w = cls->spill_bytes;
                if (float_class && fn->value_width && u < fn->value_meta_cap
                    && fn->value_width[u] > 0)
                    w = fn->value_width[u];
                wid[u] = w;
                int deg = 0;
                for (size_t j = 0; j < g.nodes[u].degree; j++) {
                    int nb = g.nodes[u].neighbors[j];
                    if (nb >= 0 && nb < nv && in_spilled[nb]) deg++;
                }
                if (is_param[u] && nsp_params > 1)
                    deg += (nsp_params - 1);
                sdeg[u] = deg;
                span[u] = (liv[u].live_end >= liv[u].live_start)
                          ? (liv[u].live_end - liv[u].live_start) : 0;
            }

            /* Copy-affinity graph among non-interfering spilled values of
             * equal width so u = COPY v prefers the same spill slot. */
            InterfGraph spill_copy_aff;
            ig_init(&spill_copy_aff, nv);
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_COPY) continue;
                int d = in->dst, a = in->a;
                if (d < 0 || d >= nv || a < 0 || a >= nv || d == a) continue;
                if (!in_spilled[d] || !in_spilled[a]) continue;
                if (wid[d] != wid[a]) continue;
                if (is_param[d] && is_param[a]) continue;
                int interf = 0;
                for (size_t j = 0; j < g.nodes[d].degree; j++) {
                    if (g.nodes[d].neighbors[j] == a) { interf = 1; break; }
                }
                if (!interf)
                    ig_add_edge(&spill_copy_aff, d, a);
            }

            /* Deterministic shellsort: descending width, descending spill-
             * subgraph degree, descending live span, ascending SSA id. */
            int gap = 1;
            while (gap < nsp / 3) gap = gap * 3 + 1;
            while (gap >= 1) {
                for (int i = gap; i < nsp; i++) {
                    int key = spilled[i];
                    int j = i;
                    while (j >= gap) {
                        int prev = spilled[j - gap];
                        int swap = 0;
                        if (wid[key] != wid[prev])
                            swap = wid[key] > wid[prev];
                        else if (sdeg[key] != sdeg[prev])
                            swap = sdeg[key] > sdeg[prev];
                        else if (span[key] != span[prev])
                            swap = span[key] > span[prev];
                        else
                            swap = key < prev;
                        if (!swap) break;
                        spilled[j] = prev;
                        j -= gap;
                    }
                    spilled[j] = key;
                }
                gap /= 3;
            }

            /* Reset slots for all spilled values; assign dedicated slots
             * first so values excluded from g never alias shared slots. */
            for (int i = 0; i < nded; i++) spill_slots[dedicated[i]] = -1;
            for (int i = 0; i < nsp; i++) spill_slots[spilled[i]] = -1;

            int next_slot = 0;
            for (int i = 0; i < nded; i++)
                spill_slots[dedicated[i]] = next_slot++;
            int share_base = next_slot;

            int max_slots = share_base + nsp;
            int *forbid_stamp = xmalloc((size_t)max_slots * sizeof(int));
            memset(forbid_stamp, 0, (size_t)max_slots * sizeof(int));
            int *param_slots = xmalloc((size_t)(nsp_params > 0 ? nsp_params : 1) * sizeof(int));
            int n_param_slots = 0;
            int stamp = 0;

            for (int i = 0; i < nsp; i++) {
                int u = spilled[i];
                stamp++;
                for (size_t j = 0; j < g.nodes[u].degree; j++) {
                    int w = g.nodes[u].neighbors[j];
                    if (w >= 0 && w < nv) {
                        int sw = spill_slots[w];
                        if (sw >= share_base && sw < max_slots)
                            forbid_stamp[sw] = stamp;
                    }
                }
                if (is_param[u]) {
                    for (int p = 0; p < n_param_slots; p++) {
                        int ps = param_slots[p];
                        if (ps >= share_base && ps < max_slots)
                            forbid_stamp[ps] = stamp;
                    }
                }

                /* Prefer copy-affinity peer's slot when non-conflicting. */
                int chosen = -1;
                for (size_t j = 0; j < spill_copy_aff.nodes[u].degree; j++) {
                    int peer = spill_copy_aff.nodes[u].neighbors[j];
                    int ps = spill_slots[peer];
                    if (ps >= share_base && ps < max_slots
                        && forbid_stamp[ps] != stamp) {
                        if (chosen < 0 || ps < chosen)
                            chosen = ps;
                    }
                }
                if (chosen < 0) {
                    for (int s = share_base; s < next_slot; s++) {
                        if (forbid_stamp[s] != stamp) {
                            chosen = s;
                            break;
                        }
                    }
                }
                if (chosen < 0)
                    chosen = next_slot++;
                spill_slots[u] = chosen;
                if (is_param[u])
                    param_slots[n_param_slots++] = chosen;
            }

            num_spills = next_slot;
            free(param_slots);
            free(forbid_stamp);
            ig_free(&spill_copy_aff);
            free(span);
            free(sdeg);
            free(wid);
        }
        free(is_param);
        free(in_spilled);
        free(spilled);
        free(dedicated);
    }

    /* Build result. */
    RAResult *ra = xmalloc(sizeof(RAResult));
    ra->reg = colors;
    ra->spill_slot = spill_slots;
    ra->num_spill_slots = num_spills;
    ra->num_values = nv;
    ra->remat = remat;
    ra->remat_imm = remat_imm;
    ra->remat_base = remat_base;

    /* SIMD slots are one class-width each (32/64 bytes on x86 with YMM/ZMM,
     * 16 bytes for an arm64 Q register); GP slots are 8 bytes and kept in
     * 16-byte pairs so the frame stays ABI aligned. */
    if (float_class)
        ra->stack_size = cls->spill_bytes * num_spills;
    else {
        int slots = num_spills;
        if (slots % 2 != 0) slots++;
        ra->stack_size = cls->spill_bytes * slots;
    }

    /* Cleanup. */
    free(forbid_mask);
    free(order);
    ig_free(&g);
    liv_free(liv, nv);
    cfg_free(&cfg);

    ra_clear_pinned_alloca_skip();
    return ra;
}

/* ================================================================== */
/* Top-level entry points                                               */
/* ================================================================== */

RAResult *reg_alloc(const IRFunction *fn) {
    const RaRegClasses *cls = ra_classes_current();
    return ra_alloc_class(fn, 0, &cls->gp);
}

RAResult *reg_alloc_xmm(const IRFunction *fn) {
    const RaRegClasses *cls = ra_classes_current();
    return ra_alloc_class(fn, 1, &cls->simd);
}

void ra_result_free(RAResult *ra) {
    if (!ra) return;
    free(ra->reg);
    free(ra->spill_slot);
    free(ra->remat);
    free(ra->remat_imm);
    free(ra->remat_base);
    free(ra);
}
